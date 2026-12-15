#include <stdbool.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/queue.h"

#include "../../src/ble_protocol/app/action_executor.c"

struct host_queue {
    size_t capacity;
    size_t item_size;
    size_t count;
    size_t head;
    size_t tail;
    unsigned char *items;
};

struct host_timer {
    esp_timer_cb_t callback;
    void *arg;
    bool active;
    int64_t deadline_us;
};

static struct host_timer timers[3];
static size_t timer_count;
static int64_t now_us;
static int fail_next_timer_start;
static bool fail_stop;
static int fail_next_gpio_set;
static int fail_next_gpio_get;
static int gpio_levels[32];
static bool require_on_writes;
static int fail_write, fail_release, wrong_read, fail_hold;
static unsigned releases, held_pins, configs;
static bool fail_config, restoring;
static runtime_event_t events[32];
static size_t event_count;
static bool event_publish_result = true;
static size_t sleep_attempt_finished_count;
static bool dispatch_locked, gate, deny_lock, deny_gate, abort_sleep;
static unsigned preparations, samples;
static jmp_buf actions_done;
static bool timeout_during_sample;
static power_sleep_block_reason_t block_reason = POWER_BLOCK_ACTION;
static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size) {
    struct host_queue *queue = calloc(1, sizeof(*queue));
    if (!queue) return NULL;
    queue->items = calloc(length, item_size);
    if (!queue->items) {
        free(queue);
        return NULL;
    }
    queue->capacity = length;
    queue->item_size = item_size;
    return queue;
}

BaseType_t xQueueSend(QueueHandle_t handle, const void *item, TickType_t wait) {
    (void)wait;
    struct host_queue *queue = handle;
    if (!queue || queue->count == queue->capacity) return pdFALSE;
    memcpy(queue->items + queue->tail * queue->item_size, item,
           queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->capacity;
    ++queue->count;
    return pdTRUE;
}

BaseType_t xQueueSendFromISR(QueueHandle_t queue, const void *item,
                             BaseType_t *higher_priority_task_woken) {
    if (higher_priority_task_woken) *higher_priority_task_woken = pdFALSE;
    return xQueueSend(queue, item, 0);
}

BaseType_t xQueueReceive(QueueHandle_t handle, void *item, TickType_t wait) {
    (void)wait;
    struct host_queue *queue = handle;
    if (timeout_during_sample && queue && !queue->count) longjmp(actions_done, 1);
    if (!queue || queue->count == 0U) return pdFALSE;
    memcpy(item, queue->items + queue->head * queue->item_size,
           queue->item_size);
    queue->head = (queue->head + 1U) % queue->capacity;
    --queue->count;
    return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t handle) {
    struct host_queue *queue = handle;
    return queue ? (UBaseType_t)queue->count : 0U;
}

void vTaskDelay(TickType_t ticks) {
    (void)ticks;
}

BaseType_t xTaskCreate(void (*task)(void *), const char *name,
                       uint32_t stack_depth, void *arg, UBaseType_t priority,
                       void *task_handle) {
    (void)task;
    (void)name;
    (void)stack_depth;
    (void)arg;
    (void)priority;
    (void)task_handle;
    return pdPASS;
}

esp_timer_handle_t unused_timer;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args,
                           esp_timer_handle_t *timer) {
    if (timer_count >= sizeof(timers) / sizeof(timers[0])) return ESP_FAIL;
    struct host_timer *created = &timers[timer_count++];
    created->callback = args->callback;
    created->arg = args->arg;
    *timer = created;
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us) {
    if (fail_next_timer_start) {
        --fail_next_timer_start;
        return ESP_FAIL;
    }
    timer->active = true;
    timer->deadline_us = now_us + (int64_t)timeout_us;
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t timer) {
    if (fail_stop) return ESP_FAIL;
    if (timer) timer->active = false;
    return ESP_OK;
}

int64_t esp_timer_get_time(void) {
    return now_us;
}

esp_err_t gpio_set_level(gpio_num_t gpio_num, int level) {
    if (require_on_writes) {
        CHECK((gpio_num == GPIO_NUM_3 && level == 1) ||
              (gpio_num == GPIO_NUM_10 && level == 0));
    }
    if (fail_write && fail_write == gpio_num) return ESP_FAIL;
    if (fail_next_gpio_set) {
        --fail_next_gpio_set;
        return ESP_FAIL;
    }
    if (gpio_num < 0 || gpio_num >= 32) return ESP_ERR_INVALID_ARG;
    gpio_levels[gpio_num] = level;
    return ESP_OK;
}

int gpio_get_level(gpio_num_t gpio_num) {
    if (restoring) CHECK(releases == ((1U << 3) | (1U << 10)));
    if (wrong_read && wrong_read == gpio_num) return !gpio_levels[gpio_num];
    if (fail_next_gpio_get) {
        --fail_next_gpio_get;
        return -1;
    }
    if (gpio_num < 0 || gpio_num >= 32) return -1;
    return gpio_levels[gpio_num];
}
esp_err_t gpio_config(const gpio_config_t *config) {
    if (config->pin_bit_mask == (1U << GPIO_NUM_0)) return ESP_OK;
    CHECK(config->pin_bit_mask == ((1U << 3) | (1U << 10)));
    CHECK(config->mode == GPIO_MODE_INPUT_OUTPUT);
    ++configs;
    return fail_config ? ESP_FAIL : ESP_OK;
}
void gpio_deep_sleep_hold_dis(void) { CHECK(configs); }
esp_err_t gpio_hold_dis(gpio_num_t pin) {
    releases |= 1U << pin;
    if (pin == fail_release) return ESP_FAIL;
    held_pins &= ~(1U << pin);
    return ESP_OK;
}
esp_err_t gpio_hold_en(gpio_num_t pin) {
    if (pin == fail_hold) return ESP_FAIL;
    held_pins |= 1U << pin;
    return ESP_OK;
}
void gpio_deep_sleep_hold_en(void) {}

const char *esp_err_to_name(esp_err_t error) {
    (void)error;
    return "host error";
}

bool event_bus_publish(const runtime_event_t *event) {
    if (event_count < sizeof(events) / sizeof(events[0])) {
        events[event_count++] = *event;
    }
    return event_publish_result;
}

bool event_bus_publish_isr(const runtime_event_t *event) {
    return event_bus_publish(event);
}

bool event_bus_lock_dispatch(uint32_t timeout_ms) {
    (void)timeout_ms;
    CHECK(!dispatch_locked);
    dispatch_locked = !deny_lock;
    return dispatch_locked;
}

void event_bus_unlock_dispatch(void) {
    CHECK(dispatch_locked && !gate);
    dispatch_locked = false;
}
bool event_bus_begin_sleep_gate(void) {
    CHECK(dispatch_locked && !gate);
    gate = !deny_gate;
    return gate;
}
void event_bus_cancel_sleep_gate(void) { CHECK(gate); gate = false; }
bool event_bus_sleep_abort_requested(void) { return abort_sleep; }
size_t event_bus_pending(void) { return 0; }
void load_runtime_get_power_snapshot(power_snapshot_t *out) { memset(out, 0, sizeof(*out)); }
bool load_runtime_prepare_sleep(void) {
    CHECK(dispatch_locked && gate && !action_executor_pending());
    ++preparations;
    return false;
}
void load_runtime_sleep_attempt_finished(void) {
    ++sleep_attempt_finished_count;
}
bool ina226_get_single_sample_ex(ina226_sample_t *sample, esp_err_t *error) {
    CHECK(!gate);
    if (timeout_during_sample) {
        CHECK(s_measure_timer->active);
        s_measure_timer->active = false;
        s_measure_timer->callback(s_measure_timer->arg);
        CHECK(action_executor_pending() == 1 && !gate);
    }
    ++samples;
    (void)sample;
    *error = ESP_FAIL;
    return false;
}
bool gap_ble_start(uint32_t operation_id) { (void)operation_id; return false; }
bool gap_start_advertising(uint32_t operation_id, uint32_t request_id,
                           uint32_t duration_ms) {
    (void)operation_id; (void)request_id; (void)duration_ms; return false;
}
bool gap_refresh_advertising(uint32_t operation_id, uint32_t request_id,
                             uint32_t duration_ms) {
    (void)operation_id; (void)request_id; (void)duration_ms; return false;
}
void gap_disconnect_client(uint16_t conn_handle) { (void)conn_handle; }
bool gap_ble_stop(void) { return true; }
const char *power_manager_block_reason_name(power_sleep_block_reason_t reason) {
    (void)reason;
    return "host";
}
power_sleep_block_reason_t power_manager_sleep_block_reason(
    const power_snapshot_t *snapshot) {
    (void)snapshot;
    return block_reason;
}

static void reset_events(void) {
    event_count = 0;
    memset(events, 0, sizeof(events));
}

static void execute_next(void) {
    runtime_command_t command;
    CHECK(xQueueReceive(s_queue, &command, 0) == pdTRUE);
    execute_command(&command);
}

static void submit_and_execute(runtime_command_t command) {
    CHECK(action_executor_submit(&command));
    execute_next();
}

static size_t count_events(runtime_event_kind_t kind, uint32_t operation_id) {
    size_t count = 0;
    for (size_t i = 0; i < event_count; ++i) {
        if (events[i].kind == kind &&
            events[i].operation_id == operation_id) ++count;
    }
    return count;
}

bool esp_timer_is_active(esp_timer_handle_t timer) {
    return timer->active;
}

static void expire_phase(void) {
    CHECK(s_beep_timer->active);
    now_us = s_beep_timer->deadline_us;
    s_beep_timer->active = false;
    s_beep_timer->callback(s_beep_timer->arg);
}

static void test_first_on_command(void) {
    runtime_command_t on = runtime_command_make(RCMD_LOAD_OUTPUT_ON, 38);
    on.bool_value = true;
    require_on_writes = true;
    fail_config = true;
    submit_and_execute(on);
    CHECK(count_events(RTEVT_LOAD_GPIO_FAILED, 38) == 1 && !releases);
    bool matches = false;
    CHECK(load_output_verify(true, &matches) == ESP_ERR_INVALID_STATE);
    fail_config = false;
    restoring = true;
    on.operation_id++;
    submit_and_execute(on);
    CHECK(count_events(RTEVT_LOAD_GPIO_APPLIED, 39) == 1 && configs == 2);
    CHECK(load_output_verify(true, &matches) == ESP_OK && matches);
    restoring = false;
    on.operation_id++;
    submit_and_execute(on);
    CHECK(count_events(RTEVT_LOAD_GPIO_APPLIED, 40) == 1 && configs == 2);
    require_on_writes = false;
    reset_events();
}

static void test_output_recovery(void) {
    restoring = true;
    fail_hold = 10;
    CHECK(load_output_hold() == ESP_FAIL && held_pins == (1U << 3));
    fail_hold = 0;
    for (int pin = 3; pin <= 10; pin += 7) {
        releases = 0;
        fail_write = pin;
        CHECK(load_output_restore(true) == ESP_FAIL && !releases);
        CHECK(load_output_restore(false) == ESP_FAIL && !releases);
        fail_write = 0;
        fail_config = true;
        CHECK(load_output_restore(true) == ESP_FAIL && !releases);
        fail_config = false;
        fail_release = pin;
        CHECK(load_output_restore(true) == ESP_FAIL);
        fail_release = 0;
        CHECK(load_output_restore(false) == ESP_OK && !held_pins);
        CHECK(!gpio_levels[3] && gpio_levels[10]);
        wrong_read = pin;
        CHECK(load_output_restore(true) == ESP_FAIL);
        CHECK(load_output_set(false) == ESP_FAIL);
        CHECK(load_output_set(true) == ESP_FAIL);
        CHECK(gpio_levels[3] && !gpio_levels[10]);
        wrong_read = 0;
    }
    unsigned before = configs;
    require_on_writes = true;
    runtime_command_t restore = runtime_command_make(RCMD_LOAD_OUTPUT_RESTORE_ON, 41);
    restore.bool_value = true;
    fail_next_gpio_get = 1;
    CHECK(action_executor_submit(&restore));
    CHECK(!action_executor_submit(&restore));
    execute_next();
    CHECK(count_events(RTEVT_LOAD_GPIO_FAILED, 41) == 1);
    CHECK(gpio_levels[3] && !gpio_levels[10]);
    restore.operation_id++;
    submit_and_execute(restore);
    CHECK(count_events(RTEVT_LOAD_GPIO_APPLIED, 42) == 1);
    CHECK(configs == before + 2 && !action_executor_restoring());
    require_on_writes = false;
    restoring = false;
    reset_events();
}

int main(void) {
    CHECK(action_executor_init());
    test_first_on_command();
    test_output_recovery();
    buzzer_fsm_t owner = {0};
    buzzer_fsm_config_t config = {
        .enabled = true, .button_ms = 80, .error_on_ms = 80,
        .error_off_ms = 40, .error_repeats = 3,
    };
    CHECK(buzzer_fsm_init(&owner, &buzzer_io));
    CHECK(!gpio_levels[GPIO_NUM_0]);
    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_ERROR, ++now_us));
    CHECK(!buzzer_fsm_init(&owner, &buzzer_io));
    CHECK(gpio_levels[GPIO_NUM_0]);
    event_publish_result = false;
    for (int i = 0; i < 5; ++i) {
        CHECK(gpio_levels[GPIO_NUM_0] == !(i % 2));
        CHECK(s_beep_timer->deadline_us - now_us == (i % 2 ? 40000 : 80000));
        CHECK(!buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, now_us));
        phase_callback(&owner); /* stale callback */
        CHECK(owner.state == BUZZER_FSM_BEEPING);
        expire_phase();
    }
    CHECK(!gpio_levels[GPIO_NUM_0]);
    CHECK(owner.state == BUZZER_FSM_IDLE);
    CHECK(event_count == 0);
    event_publish_result = true;

    fail_next_gpio_set = 1;
    CHECK(!buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    CHECK(owner.state == BUZZER_FSM_IDLE);
    fail_next_timer_start = 1;
    CHECK(!buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    CHECK(!gpio_levels[GPIO_NUM_0]);
    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_ERROR, ++now_us));
    fail_next_timer_start = 1;
    expire_phase();
    CHECK(owner.state == BUZZER_FSM_IDLE);
    CHECK(!gpio_levels[GPIO_NUM_0]);

    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_ERROR, ++now_us));
    expire_phase();
    fail_next_gpio_set = 1;
    expire_phase();
    CHECK(owner.state == BUZZER_FSM_IDLE);
    CHECK(!gpio_levels[GPIO_NUM_0]);

    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    fail_next_gpio_set = 2;
    expire_phase();
    CHECK(owner.state == BUZZER_FSM_FAULT);
    CHECK(gpio_levels[GPIO_NUM_0]);
    CHECK(!buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_FAULT);
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_IDLE);
    CHECK(!gpio_levels[GPIO_NUM_0]);

    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_ERROR, ++now_us));
    now_us += 400000;
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_BEEPING && !owner.phase_on);
    CHECK(owner.repeats_left == 2 && s_beep_timer->active);
    fail_stop = true;
    now_us += 400000;
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_FAULT && !gpio_levels[GPIO_NUM_0]);
    fail_stop = false;
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_IDLE && !s_beep_timer->active);

    runtime_command_t queued = runtime_command_make(RCMD_NONE, 0);
    for (size_t i = 0; i < ACTION_QUEUE_DEPTH; ++i) CHECK(action_executor_submit(&queued));
    CHECK(!action_executor_submit(&queued));
    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    CHECK(gpio_levels[GPIO_NUM_0]);
    now_us += 400000;
    buzzer_check_deadline(&owner);
    CHECK(owner.state == BUZZER_FSM_IDLE && !s_beep_timer->active);
    CHECK(buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    phase_callback(&owner);
    CHECK(gpio_levels[GPIO_NUM_0]);
    config.enabled = false;
    expire_phase();
    CHECK(!buzzer_try_play(&owner, &config, BUZZER_PATTERN_NORMAL, ++now_us));
    for (size_t i = 0; i < ACTION_QUEUE_DEPTH; ++i) execute_next();
    CHECK(!gpio_levels[GPIO_NUM_0]);

    reset_events();
    runtime_command_t load_off = runtime_command_make(RCMD_LOAD_OUTPUT_OFF, 7);
    load_off.bool_value = false;
    fail_next_gpio_set = 1;
    submit_and_execute(load_off);
    CHECK(count_events(RTEVT_LOAD_GPIO_FAILED, 7) == 1);
    reset_events();
    runtime_command_t load_on = runtime_command_make(RCMD_LOAD_OUTPUT_ON, 8);
    load_on.bool_value = true;
    submit_and_execute(load_on);
    CHECK(count_events(RTEVT_LOAD_GPIO_APPLIED, 8) == 1);
    CHECK(gpio_levels[GPIO_NUM_3] == 1);
    CHECK(gpio_levels[GPIO_NUM_10] == 0);

    reset_events();
    event_publish_result = false;
    load_off.operation_id = 14;
    submit_and_execute(load_off);
    event_publish_result = true;
    CHECK(gpio_levels[GPIO_NUM_3] == 0);
    CHECK(gpio_levels[GPIO_NUM_10] == 1);
    runtime_command_t verify_off =
        runtime_command_make(RCMD_LOAD_OUTPUT_VERIFY, 14);
    verify_off.bool_value = false;
    submit_and_execute(verify_off);
    CHECK(count_events(RTEVT_LOAD_GPIO_VERIFIED, 14) == 1);
    CHECK(events[event_count - 1].command_kind == RCMD_LOAD_OUTPUT_OFF);
    CHECK(events[event_count - 1].bool_value);
    CHECK(events[event_count - 1].error == ESP_OK);

    reset_events();
    event_publish_result = false;
    load_on.operation_id = 15;
    submit_and_execute(load_on);
    event_publish_result = true;
    CHECK(gpio_levels[GPIO_NUM_3] == 1);
    CHECK(gpio_levels[GPIO_NUM_10] == 0);
    runtime_command_t verify_on =
        runtime_command_make(RCMD_LOAD_OUTPUT_VERIFY, 15);
    verify_on.bool_value = true;
    submit_and_execute(verify_on);
    CHECK(count_events(RTEVT_LOAD_GPIO_VERIFIED, 15) == 1);
    CHECK(events[event_count - 1].command_kind == RCMD_LOAD_OUTPUT_ON);
    CHECK(events[event_count - 1].bool_value);
    CHECK(events[event_count - 1].error == ESP_OK);

    reset_events();
    gpio_levels[GPIO_NUM_10] = 1;
    verify_on.operation_id = 16;
    submit_and_execute(verify_on);
    CHECK(!events[event_count - 1].bool_value);
    CHECK(events[event_count - 1].error == ESP_OK);
    CHECK(gpio_levels[GPIO_NUM_10] == 1);

    reset_events();
    fail_next_gpio_get = 1;
    verify_on.operation_id = 17;
    submit_and_execute(verify_on);
    CHECK(!events[event_count - 1].bool_value);
    CHECK(events[event_count - 1].error != ESP_OK);

    reset_events();
    event_publish_result = false;
    runtime_command_t sleep = runtime_command_make(RCMD_ENTER_DEEP_SLEEP, 0);
    size_t sleep_finished_before = sleep_attempt_finished_count;
    execute_command(&sleep);
    CHECK(sleep_attempt_finished_count == sleep_finished_before + 1U);
    event_publish_result = true;
    CHECK(!preparations);
    block_reason = POWER_SLEEP_ALLOWED;
    for (unsigned i = 0; i < 3; ++i) {
        deny_lock = i == 0;
        deny_gate = i == 1;
        abort_sleep = i == 2;
        execute_command(&sleep);
        CHECK(!preparations && !gate && !dispatch_locked);
    }
    abort_sleep = false;
    runtime_command_t measure = runtime_command_make(RCMD_INA_REQUEST, 99);
    unsigned before = samples;
    CHECK(action_executor_submit(&sleep));
    CHECK(action_executor_submit(&measure));
    execute_next();
    CHECK(!preparations && !gate && !dispatch_locked);
    CHECK(action_executor_submit(&sleep));
    execute_next();
    CHECK(samples == before + 1 && !preparations);
    execute_next();
    CHECK(preparations == 1 && !gate && !dispatch_locked);
    CHECK(sleep_attempt_finished_count == sleep_finished_before + 6U);

    /* A logical deadline cannot free the executor inside a synchronous read. */
    reset_events();
    measure.context = MEASURE_NEED_CHARGING;
    measure.request_id = 123;
    runtime_command_t timeout = measure;
    timeout.kind = RCMD_START_MEASURE_TIMEOUT;
    timeout.duration_ms = 100;
    CHECK(action_executor_submit(&timeout));
    CHECK(action_executor_submit(&measure));
    timeout_during_sample = true;
    if (!setjmp(actions_done)) action_executor_task(NULL);
    timeout_during_sample = false;
    CHECK(count_events(RTEVT_MEASURE_TIMEOUT, 99) == 1);
    CHECK(count_events(RTEVT_INA_SAMPLE_FAILED, 99) == 1);
    CHECK(!action_executor_pending() && preparations == 1);

    if (failures != 0) {
        fprintf(stderr, "%d action-executor assertions failed\n", failures);
        return EXIT_FAILURE;
    }
    puts("action executor tests passed");
    return EXIT_SUCCESS;
}
