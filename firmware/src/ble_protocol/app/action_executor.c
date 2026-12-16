#include <stdatomic.h>
#include "action_executor.h"

#include <sys/time.h>

#include "board_config.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "event_bus.h"
#include "gap.h"
#include "ina226.h"
#include "load_output.h"
#include "load_runtime.h"
#include "power_manager.h"

#define ACTION_QUEUE_DEPTH 32U
#define ACTION_SUBMIT_WAIT_MS 50U

static const char *TAG = "action";
static QueueHandle_t s_queue;
static atomic_bool s_restoring;

bool action_executor_restoring(void) {
    return atomic_load(&s_restoring);
}
static volatile bool s_busy;
static volatile bool s_executing_sleep;

static esp_timer_handle_t s_measure_timer;
static esp_timer_handle_t s_beep_timer;
static portMUX_TYPE s_beep_mux = portMUX_INITIALIZER_UNLOCKED;

static void phase_callback(void *owner) {
    buzzer_timer_elapsed(owner);
}

static bool prepare_buzzer(void *owner) {
    const gpio_config_t output = {
        .pin_bit_mask = 1ULL << BOARD_BUZZER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_timer_create_args_t timer = {
        .callback = phase_callback,
        .arg = owner,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "buzzer",
    };
    return gpio_config(&output) == ESP_OK &&
           esp_timer_create(&timer, &s_beep_timer) == ESP_OK;
}

static void phase_lock(void) { portENTER_CRITICAL(&s_beep_mux); }
static void phase_unlock(void) { portEXIT_CRITICAL(&s_beep_mux); }
static bool phase_level(bool high) { return gpio_set_level(BOARD_BUZZER_GPIO, high) == ESP_OK; }
static bool phase_arm(uint64_t us) { return esp_timer_start_once(s_beep_timer, us) == ESP_OK; }
static bool phase_armed(void) { return esp_timer_is_active(s_beep_timer); }
static bool phase_stop(void) {
    return esp_timer_stop(s_beep_timer) == ESP_OK || !phase_armed();
}

const buzzer_io_t buzzer_io = {
    .prepare = prepare_buzzer,
    .lock = phase_lock, .unlock = phase_unlock, .now = esp_timer_get_time,
    .level = phase_level, .arm = phase_arm, .stop = phase_stop, .armed = phase_armed,
};

static volatile uint32_t s_measure_request_id;
static volatile uint32_t s_measure_operation_id;
static volatile measure_context_t s_measure_context;

static int64_t wall_time_us(void) {
    struct timeval now;
    gettimeofday(&now, NULL);
    return (int64_t)now.tv_sec * 1000000LL + now.tv_usec;
}

static void publish_simple(runtime_event_kind_t kind, uint32_t operation_id) {
    runtime_event_t event = runtime_event_make(kind, wall_time_us());
    event.operation_id = operation_id;
    event_bus_publish(&event);
}

static void publish_action_failure(runtime_command_kind_t command_kind,
                                   uint32_t operation_id,
                                   uint32_t request_id,
                                   measure_context_t context,
                                   int32_t error) {
    runtime_event_t event = runtime_event_make(RTEVT_ACTION_FAILED,
                                               wall_time_us());
    event.command_kind = (int32_t)command_kind;
    event.operation_id = operation_id;
    event.request_id = request_id;
    event.context = context;
    event.error = error;
    event_bus_publish(&event);
}

static void measure_timer_cb(void *arg) {
    (void)arg;
    runtime_event_t event = runtime_event_make(RTEVT_MEASURE_TIMEOUT,
                                               wall_time_us());
    event.request_id = s_measure_request_id;
    event.operation_id = s_measure_operation_id;
    event.context = s_measure_context;
    event_bus_publish(&event);
}

static void execute_load_output(const runtime_command_t *command) {
    esp_err_t err = command->kind == RCMD_LOAD_OUTPUT_RESTORE_ON
                        ? load_output_restore(true)
                        : load_output_set(command->bool_value);
    runtime_event_t event = runtime_event_make(
        err == ESP_OK ? RTEVT_LOAD_GPIO_APPLIED : RTEVT_LOAD_GPIO_FAILED,
        wall_time_us());
    event.monotonic_timestamp_us = esp_timer_get_time();
    event.operation_id = command->operation_id;
    event.bool_value = command->bool_value;
    event.error = (int32_t)err;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "load output %s failed: %s",
                 command->bool_value ? "ON" : "OFF", esp_err_to_name(err));
    }
    event_bus_publish(&event);
}

static void execute_load_output_verify(const runtime_command_t *command) {
    bool matches = false;
    esp_err_t err = load_output_verify(command->bool_value, &matches);
    runtime_event_t event = runtime_event_make(RTEVT_LOAD_GPIO_VERIFIED,
                                                wall_time_us());
    event.monotonic_timestamp_us = esp_timer_get_time();
    event.operation_id = command->operation_id;
    event.command_kind = command->bool_value ? RCMD_LOAD_OUTPUT_ON
                                             : RCMD_LOAD_OUTPUT_OFF;
    event.bool_value = err == ESP_OK && matches;
    event.error = (int32_t)err;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "load output level read failed: %s", esp_err_to_name(err));
    }
    event_bus_publish(&event);
}

static void execute_ina_request(const runtime_command_t *command) {
    ina226_sample_t sample;
    esp_err_t err = ESP_OK;
    bool ok = ina226_get_single_sample_ex(&sample, &err);
    if (command->context == MEASURE_NEED_CHARGING) {
        /* The correlated result supersedes the operation timeout. */
        esp_timer_stop(s_measure_timer);
    }
    runtime_event_t event = runtime_event_make(
        ok ? RTEVT_INA_SAMPLE_OK : RTEVT_INA_SAMPLE_FAILED, wall_time_us());
    event.monotonic_timestamp_us = esp_timer_get_time();
    event.operation_id = command->operation_id;
    event.request_id = command->request_id;
    event.context = command->context;
    event.error = (int32_t)err;
    if (ok) {
        event.voltage_v = sample.voltage_v;
        event.current_ma = sample.current_ma;
    }
    event_bus_publish(&event);
}

static void execute_ble_command(const runtime_command_t *command) {
    switch (command->kind) {
        case RCMD_BLE_START:
            if (!gap_ble_start(command->operation_id)) {
                publish_action_failure(command->kind, command->operation_id,
                                       command->request_id, command->context,
                                       RUNTIME_ERROR_ACTION_REJECTED);
            }
            break;
        case RCMD_BLE_START_ADVERTISING:
            if (!gap_start_advertising(command->operation_id,
                                       command->request_id,
                                       command->duration_ms)) {
                publish_action_failure(command->kind, command->operation_id,
                                       command->request_id, command->context,
                                       RUNTIME_ERROR_ACTION_REJECTED);
            }
            break;
        case RCMD_BLE_REFRESH_ADVERTISING:
            if (!gap_refresh_advertising(command->operation_id,
                                         command->request_id,
                                         command->duration_ms)) {
                publish_action_failure(command->kind, command->operation_id,
                                       command->request_id, command->context,
                                       RUNTIME_ERROR_ACTION_REJECTED);
            }
            break;
        case RCMD_BLE_DISCONNECT:
            gap_disconnect_client(command->conn_handle);
            break;
        case RCMD_BLE_STOP: {
            runtime_event_t result = runtime_event_make(
                gap_ble_stop() ? RTEVT_BLE_STOPPED : RTEVT_BLE_STOP_FAILED, 0);
            result.operation_id = command->operation_id;
            result.request_id = command->request_id;
            result.monotonic_timestamp_us = esp_timer_get_time();
            event_bus_publish(&result);
            break;
        }
        default:
            break;
    }
}

static void execute_sleep(void) {
    s_executing_sleep = true;

    /* Keep the dispatcher from mutating FSM state or submitting commands
     * while the final gate is evaluated.  Producers may still publish, but
     * the armed gate rejects them and requests an abort. */
    if (!event_bus_lock_dispatch(100)) {
        s_executing_sleep = false;
        publish_simple(RTEVT_SLEEP_ABORTED, 0);
        load_runtime_sleep_attempt_finished();
        return;
    }
    if (!event_bus_begin_sleep_gate()) {
        event_bus_unlock_dispatch();
        s_executing_sleep = false;
        publish_simple(RTEVT_SLEEP_ABORTED, 0);
        load_runtime_sleep_attempt_finished();
        return;
    }

    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    bool gate_ok = !event_bus_sleep_abort_requested() &&
                   event_bus_pending() == 0 &&
                   action_executor_pending() == 0;
    power_sleep_block_reason_t reason =
        power_manager_sleep_block_reason(&snapshot);
    bool can_sleep = gate_ok && reason == POWER_SLEEP_ALLOWED;

    bool woke = can_sleep && load_runtime_prepare_sleep();

    event_bus_cancel_sleep_gate();
    event_bus_unlock_dispatch();
    s_executing_sleep = false;
    if (woke) {
        load_runtime_sleep_attempt_finished();
        return;
    }
    ESP_LOGI(TAG, "sleep aborted reason=%s gate_ok=%d",
             power_manager_block_reason_name(reason), (int)gate_ok);
    publish_simple(RTEVT_SLEEP_ABORTED, 0);
    load_runtime_sleep_attempt_finished();
}

static void execute_command(const runtime_command_t *command) {
    switch (command->kind) {
        case RCMD_LOAD_OUTPUT_RESTORE_ON:
        case RCMD_LOAD_OUTPUT_ON:
        case RCMD_LOAD_OUTPUT_OFF:
            execute_load_output(command);
            if (command->kind == RCMD_LOAD_OUTPUT_RESTORE_ON) {
                atomic_store(&s_restoring, false);
            }
            break;
        case RCMD_LOAD_OUTPUT_VERIFY:
            execute_load_output_verify(command);
            break;

        case RCMD_INA_REQUEST:
            execute_ina_request(command);
            break;

        case RCMD_START_MEASURE_TIMEOUT:
            s_measure_request_id = command->request_id;
            s_measure_operation_id = command->operation_id;
            s_measure_context = command->context;
            esp_timer_stop(s_measure_timer);
            {
                esp_err_t err = esp_timer_start_once(
                    s_measure_timer,
                    (uint64_t)command->duration_ms * 1000ULL);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "measure timeout start failed: %s",
                             esp_err_to_name(err));
                    publish_action_failure(RCMD_START_MEASURE_TIMEOUT,
                                           command->operation_id,
                                           command->request_id,
                                           command->context, err);
                }
            }
            break;
        case RCMD_CANCEL_MEASURE_TIMEOUT:
            esp_timer_stop(s_measure_timer);
            break;

        case RCMD_BLE_START:
        case RCMD_BLE_START_ADVERTISING:
        case RCMD_BLE_REFRESH_ADVERTISING:
        case RCMD_BLE_DISCONNECT:
        case RCMD_BLE_STOP:
            execute_ble_command(command);
            break;

        case RCMD_ENTER_DEEP_SLEEP:
            execute_sleep();
            break;

        default:
            break;
    }
}

static void action_executor_task(void *arg) {
    (void)arg;
    for (;;) {
        runtime_command_t command;
        if (xQueueReceive(s_queue, &command, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (command.kind == RCMD_ENTER_DEEP_SLEEP) {
                s_executing_sleep = true;
            } else {
                s_busy = true;
            }
            execute_command(&command);
            s_busy = false;
            s_executing_sleep = false;
        }
    }
}

static esp_timer_handle_t create_timer(esp_timer_cb_t callback,
                                       const char *name) {
    esp_timer_create_args_t args = {
        .callback = callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = name,
    };
    esp_timer_handle_t timer = NULL;
    if (esp_timer_create(&args, &timer) != ESP_OK) return NULL;
    return timer;
}

bool action_executor_init(void) {
    if (s_queue) return true;
    s_queue = xQueueCreate(ACTION_QUEUE_DEPTH, sizeof(runtime_command_t));
    if (!s_queue) return false;

    s_measure_timer = create_timer(measure_timer_cb, "ina_timeout");
    if (!s_measure_timer) {
        ESP_LOGE(TAG, "timer allocation failed");
        return false;
    }
    /* Must preempt the dispatcher to acquire its lock for the sleep gate. */
    if (xTaskCreate(action_executor_task, "actions", 4096, NULL, 6, NULL) !=
        pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        return false;
    }
    return true;
}

bool action_executor_submit(const runtime_command_t *command) {
    if (!command || !s_queue) return false;
    bool restore = command->kind == RCMD_LOAD_OUTPUT_RESTORE_ON;
    if (restore && atomic_exchange(&s_restoring, true)) return false;
    if (xQueueSend(s_queue, command,
                   pdMS_TO_TICKS(ACTION_SUBMIT_WAIT_MS)) != pdTRUE) {
        if (restore) atomic_store(&s_restoring, false);
        ESP_LOGE(TAG, "command queue full kind=%d", (int)command->kind);
        return false;
    }
    return true;
}

size_t action_executor_pending(void) {
    if (!s_queue) return 0;
    size_t queued = (size_t)uxQueueMessagesWaiting(s_queue);
    if (s_busy && !s_executing_sleep) ++queued;
    return queued;
}
