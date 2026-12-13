#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "action_executor.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "load_output.h"
#include "runtime_config.h"

#ifndef NDEBUG
#error "Run boot failure tests with assertions disabled"
#endif

void app_main(void);
enum failure {
    NONE, ISR_ALREADY_INSTALLED, NVS, LED_CONFIG, LED_LEVEL, BUTTON_CONFIG,
    ISR_SERVICE, ISR_HANDLER, EVENT_BUS, EXECUTOR, I2C, TERM_TIMER, PAIR_TIMER
};
static enum failure failure;
static bool runtime_created;
esp_timer_handle_t g_term_timer, g_pair_timer;

esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }
esp_err_t nvs_flash_init(void) { return failure == NVS ? ESP_FAIL : ESP_OK; }
esp_err_t shared_i2c_bus_init(void) { return failure == I2C ? ESP_FAIL : ESP_OK; }
esp_err_t load_output_restore(bool enabled) { return ESP_OK; }
esp_err_t load_output_set(bool enabled) { return ESP_OK; }

esp_err_t gpio_config(const gpio_config_t *config) {
    if (failure == LED_CONFIG && config->pin_bit_mask == (1ULL << GPIO_NUM_1))
        return ESP_FAIL;
    if (failure == BUTTON_CONFIG && config->pin_bit_mask == (1ULL << GPIO_NUM_19))
        return ESP_FAIL;
    return ESP_OK;
}

esp_err_t gpio_set_level(gpio_num_t pin, int level) {
    return failure == LED_LEVEL && pin == GPIO_NUM_1 ? ESP_FAIL : ESP_OK;
}
int gpio_get_level(gpio_num_t pin) { return 1; }
esp_err_t gpio_install_isr_service(int flags) {
    if (failure == ISR_ALREADY_INSTALLED) return ESP_ERR_INVALID_STATE;
    return failure == ISR_SERVICE ? ESP_FAIL : ESP_OK;
}
esp_err_t gpio_isr_handler_add(gpio_num_t pin, void (*handler)(void *), void *arg) {
    return failure == ISR_HANDLER && pin == GPIO_NUM_19 ? ESP_FAIL : ESP_OK;
}

bool event_bus_init(void) { return failure != EVENT_BUS; }
bool event_bus_publish_isr(const runtime_event_t *event) { return true; }
bool action_executor_init(void) { return failure != EXECUTOR; }
int64_t esp_timer_get_time(void) { return 1; }
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    if ((failure == TERM_TIMER && out == &g_term_timer) ||
        (failure == PAIR_TIMER && out == &g_pair_timer)) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

static void noop(void) {}
static bool idle(void) { return false; }
static bool low(bool high) { return !high; }
const buzzer_io_t buzzer_io = {
    .lock = noop, .unlock = noop, .now = esp_timer_get_time, .armed = idle, .level = low,
};

void trust_store_init(void) {}
void runtime_config_init(void) {}
void runtime_config_get(runtime_config_t *config) { *config = (runtime_config_t){0}; }
void fsm_reset(void) {}
void nvs_load_or_empty(void) {}
void ecdh_init(void) {}
void pair_mode_init(void) {}
void gap_init(void) {}
void term_cb(void *arg) {}
void pair_timeout_cb(void *arg) {}
void __wrap_load_runtime_task(void *arg) {}

BaseType_t xTaskCreate(void (*task)(void *), const char *name, uint32_t stack,
                       void *arg, UBaseType_t priority, void *handle) {
    if (strcmp(name, "runtime") || runtime_created || failure > ISR_ALREADY_INSTALLED)
        _exit(2);
    runtime_created = true;
    return pdPASS;
}

int main(void) {
    const struct rlimit no_core = {0, 0};
    if (setrlimit(RLIMIT_CORE, &no_core)) return EXIT_FAILURE;
    for (failure = NONE; failure <= PAIR_TIMER; ++failure) {
        pid_t pid = fork();
        if (!pid) {
            app_main();
            _exit(runtime_created ? 0 : 1);
        }
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) return EXIT_FAILURE;
        bool passed = failure <= ISR_ALREADY_INSTALLED
            ? WIFEXITED(status) && WEXITSTATUS(status) == 0
            : WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
        if (!passed) {
            fprintf(stderr, "boot case %d failed, status=%d\n", failure, status);
            return EXIT_FAILURE;
        }
    }
    puts("Boot: 13 NDEBUG cases passed");
    return EXIT_SUCCESS;
}
