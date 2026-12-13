#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "buzzer_init.h"
#include "driver/gpio.h"
#include "esp_timer.h"

#ifndef NDEBUG
#error "Buzzer boot failure must be tested with assertions disabled"
#endif

enum failure { NONE, PRELOAD, CONFIG, CREATE, FINAL_LOW };
static enum failure fail_at;
static int trace_fd;
static bool configured;
static int latch = 1;
static struct host_timer { bool active; } timer;

static void record(char event) {
    if (write(trace_fd, &event, 1) != 1) _exit(2);
}

esp_err_t gpio_set_level(gpio_num_t pin, int level) {
    if (pin != GPIO_NUM_0 || level != 0) _exit(3);
    record('L');
    if (fail_at == (configured ? FINAL_LOW : PRELOAD)) return ESP_FAIL;
    latch = level;
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *config) {
    if (latch != 0 || config->pin_bit_mask != (1ULL << GPIO_NUM_0) ||
        config->mode != GPIO_MODE_OUTPUT) _exit(4);
    record('G');
    if (fail_at == CONFIG) return ESP_FAIL;
    configured = true;
    return ESP_OK;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    if (!configured || latch != 0) _exit(5);
    record('T');
    if (fail_at == CREATE) return ESP_ERR_NO_MEM;
    *out = &timer;
    return ESP_OK;
}

bool esp_timer_is_active(esp_timer_handle_t handle) { return handle->active; }
int64_t esp_timer_get_time(void) { return 1; }
esp_err_t esp_timer_start_once(esp_timer_handle_t handle, uint64_t us) { _exit(6); }
esp_err_t esp_timer_stop(esp_timer_handle_t handle) { _exit(7); }

static bool check_boot(enum failure failure, const char *expected) {
    int channel[2];
    if (pipe(channel) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        close(channel[0]);
        trace_fd = channel[1];
        fail_at = failure;
        buzzer_fsm_t owner = {0};
        buzzer_init_or_abort(&owner);
        record('R'); /* Only successful initialization may return to runtime setup. */
        _exit(buzzer_fsm_state(&owner) == BUZZER_FSM_IDLE ? 0 : 8);
    }
    close(channel[1]);
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return false;
    char trace[16] = {0};
    ssize_t count = read(channel[0], trace, sizeof(trace) - 1);
    close(channel[0]);
    bool terminated = failure == NONE
        ? WIFEXITED(status) && WEXITSTATUS(status) == 0
        : WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    if (!terminated || count < 0 || strcmp(trace, expected) != 0) {
        fprintf(stderr, "failure=%d status=%d trace=%s expected=%s\n",
                failure, status, trace, expected);
        return false;
    }
    return true;
}

int main(void) {
    const struct rlimit no_core = {0, 0};
    if (setrlimit(RLIMIT_CORE, &no_core) != 0) return EXIT_FAILURE;
    if (!check_boot(PRELOAD, "L") || !check_boot(CONFIG, "LG") ||
        !check_boot(CREATE, "LGT") || !check_boot(FINAL_LOW, "LGTL") ||
        !check_boot(NONE, "LGTLR")) return EXIT_FAILURE;
    puts("Buzzer initialization: 5 NDEBUG cases passed");
    return EXIT_SUCCESS;
}
