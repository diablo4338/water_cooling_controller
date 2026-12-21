#include "load_runtime.h"

#include <math.h>
#include <string.h>
#include <sys/time.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "action_executor.h"
#include "ntc.h"
#include "shared_i2c_bus.h"
#include "buzzer_fsm.h"
#include "buzzer_init.h"
#include "aux_outputs.h"
#include "boot_check.h"
#include "connect_window.h"
#include "event_bus.h"
#include "ina226.h"
#include "load_fsm.h"
#include "gap.h"
#include "load_output.h"
#include "load_state.h"
#include "board_config.h"
#include "pair_mode.h"
#include "pair_button.h"
#include "power_manager.h"
#include "reed_detector.h"
#include "runtime_config.h"
#include "runtime_core.h"
#include "runtime_events.h"
#include "state.h"
#include "storage.h"

#define TAG "runtime"

#define RETAINED_MAGIC 0x4C4F410CU
#define PERIODIC_INTERVAL_US (1000LL * 1000LL)
#define DEADLINE_CHECK_INTERVAL_US (10LL * 1000LL)
#define BOOT_MEASUREMENT_TIMEOUT_US (10LL * 1000LL * 1000LL)
#define DISPATCH_RECEIVE_TIMEOUT_MS 10U
#define DISPATCH_LOCK_TIMEOUT_MS 100U
#define DISPATCH_EVENT_BATCH_MAX 8U
#define REED_DEADLINE_CHECK_INTERVAL_US (25LL * 1000LL)

typedef struct {
    uint32_t magic;
    load_state_t load;
    bool charging;
    bool charging_output_on;
    int64_t charging_phase_us;
    int64_t charging_end_us;
    int64_t next_periodic_us;
    int64_t reserved_reed_us; /* Preserve RTC layout across firmware updates. */
    bool charging_low_pending;
    int64_t charging_low_since_us;
    bool buzzer_low_pending;
    bool buzzer_low_alerted;
    int64_t buzzer_low_since_us;
    bool ina_voltage_valid;
    float ina_voltage_v;
} retained_state_t;

static RTC_DATA_ATTR retained_state_t s_retained;

static runtime_core_t s_core;
static load_fsm_config_t s_load_config;
static buzzer_fsm_config_t s_buzzer_config;
static ble_fsm_config_t s_ble_config;

static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_sleep_request_mux = portMUX_INITIALIZER_UNLOCKED;
static load_runtime_snapshot_t s_snapshot = {
    .temperature_c = NAN,
    .voltage_v = NAN,
    .current_ma = NAN,
};

static portMUX_TYPE s_pair_button_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_pair_button_irq_pending;
static pair_button_t s_pair_button;
static bool s_pair_cleanup_pending;
static bool s_gpio_source_pending;
static bool s_pin_wakeup_pending;
static portMUX_TYPE s_reed_irq_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_reed_irq_enabled;
static volatile uint32_t s_reed_irq_generation;
static int64_t s_reed_last_pulse_us = -1;
static reed_detector_t s_reed_detector;
static bool s_reed_publication_fault;
static bool s_reed_publication_pending;

static bool s_valid_rtc;
static bool s_boot_measurement_pending;
static bool s_event_bus_fault_reported;
static int64_t s_boot_started_us;
static bool s_periodic_pending;
static int64_t s_periodic_deadline_us;
static uint32_t s_periodic_request_id;
static bool s_sleep_requested;

static bool sleep_request_get(void) {
    portENTER_CRITICAL(&s_sleep_request_mux);
    bool requested = s_sleep_requested;
    portEXIT_CRITICAL(&s_sleep_request_mux);
    return requested;
}

static void sleep_request_set(bool requested) {
    portENTER_CRITICAL(&s_sleep_request_mux);
    s_sleep_requested = requested;
    portEXIT_CRITICAL(&s_sleep_request_mux);
}
static bool s_cycle_active;
static int64_t s_next_metrics_us;
static bool s_reed_pin_ready;
static int64_t s_next_periodic_us;
static int64_t s_next_deadline_us;
static int64_t s_next_reed_deadline_check_us;

static int64_t wall_time_us(void) {
    struct timeval now;
    gettimeofday(&now, NULL);
    return (int64_t)now.tv_sec * 1000000LL + now.tv_usec;
}

static void IRAM_ATTR pair_button_isr(void *arg) {
    (void)arg;
    portENTER_CRITICAL_ISR(&s_pair_button_mux);
    s_pair_button_irq_pending = true;
    portEXIT_CRITICAL_ISR(&s_pair_button_mux);
}

static void IRAM_ATTR reed_switch_isr(void *arg) {
    (void)arg;
    int64_t timestamp_us = esp_timer_get_time();
    uint32_t generation = 0;
    bool accepted = false;
    portENTER_CRITICAL_ISR(&s_reed_irq_mux);
    if (s_reed_irq_enabled &&
        reed_detector_debounce(&s_reed_last_pulse_us, timestamp_us)) {
        generation = s_reed_irq_generation;
        accepted = true;
    }
    portEXIT_CRITICAL_ISR(&s_reed_irq_mux);
    if (!accepted) return;

    runtime_event_t event = runtime_event_make(RTEVT_REED_PULSE, 0);
    event.operation_id = generation;
    event.monotonic_timestamp_us = timestamp_us;
    (void)event_bus_publish_isr(&event);
}

static void reed_irq_set_enabled(bool enabled, uint32_t generation) {
    portENTER_CRITICAL(&s_reed_irq_mux);
    bool new_generation = generation != s_reed_irq_generation;
    s_reed_irq_enabled = enabled;
    s_reed_irq_generation = generation;
    if (new_generation) s_reed_last_pulse_us = -1;
    portEXIT_CRITICAL(&s_reed_irq_mux);
}

static bool take_pair_button_press(void) {
    portENTER_CRITICAL(&s_pair_button_mux);
    bool pressed = s_pair_button_irq_pending;
    s_pair_button_irq_pending = false;
    portEXIT_CRITICAL(&s_pair_button_mux);
    return pressed;
}

static bool pair_button_irq_pending(void) {
    portENTER_CRITICAL(&s_pair_button_mux);
    bool pressed = s_pair_button_irq_pending;
    portEXIT_CRITICAL(&s_pair_button_mux);
    return pressed;
}

static void refresh_configs(void) {
    runtime_config_t config;
    runtime_config_get(&config);

    s_load_config.low_current_ma = (float)config.idle_current_ma;
    s_load_config.low_voltage_v = (float)config.low_voltage_threshold_mv / 1000.0f;
    s_load_config.low_current_timeout_us =
        (int64_t)config.idle_timeout_s * 1000000LL;
    s_load_config.need_charging_confirm_us = 5000000LL;
    s_load_config.measure_timeout_us = INA_MEASURE_TIMEOUT_US;
    s_load_config.charging_blink_interval_ms =
        config.charging_blink_interval_ms;

    s_buzzer_config = (buzzer_fsm_config_t) {
        .enabled = config.buzzer_enabled != 0,
        .threshold_mv = config.low_voltage_threshold_mv,
        .low_delay_s = config.buzzer_low_delay_s,
        .button_ms = config.buzzer_button_ms,
        .low_ms = config.buzzer_low_ms,
        .combined_ms = config.buzzer_combined_ms,
        .error_on_ms = 150U,
        .error_off_ms = 150U,
        .error_repeats = 3U,
    };

    s_ble_config.window_us = CONNECT_WINDOW_US;

    s_core.load_config = s_load_config;
    s_core.buzzer_config = s_buzzer_config;
    s_core.ble_config = s_ble_config;
}

static bool retained_init(esp_reset_reason_t reset) {
    bool valid = reset == ESP_RST_DEEPSLEEP &&
                 s_retained.magic == RETAINED_MAGIC &&
                 (s_retained.load.mode == LOAD_IDLE ||
                  s_retained.load.mode == LOAD_WORKING) &&
                 (!s_retained.charging ||
                  (s_retained.charging_phase_us > 0 &&
                   s_retained.charging_end_us > 0)) &&
                 s_retained.load.temperature_count <= 5 &&
                 s_retained.load.temperature_next < 5 &&
                 (!s_retained.load.low_current_pending ||
                  s_retained.load.low_current_since_us > 0) &&
                 (!s_retained.ina_voltage_valid ||
                  (isfinite(s_retained.ina_voltage_v) &&
                   s_retained.ina_voltage_v >= 0.0f));

    if (!valid) {
        memset(&s_retained, 0, sizeof(s_retained));
        s_retained.magic = RETAINED_MAGIC;
        s_retained.load.mode = LOAD_IDLE;
    }
    return valid;
}

static void snapshot_update_load(void) {
    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.load_state =
        s_core.load.state == LOAD_FSM_NEED_CHARGING
            ? LOAD_NEED_CHARGING
            : (s_core.load.output_on ? LOAD_WORKING : LOAD_IDLE);
    s_snapshot.button_pressed = s_retained.load.button_was_pressed ? 1U : 0U;
    portEXIT_CRITICAL(&s_snapshot_mux);
}

static void snapshot_set_temperature(float temperature_c) {
    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.temperature_c = temperature_c;
    portEXIT_CRITICAL(&s_snapshot_mux);
}

static void snapshot_set_measurement(bool valid, float voltage_v,
                                     float current_ma) {
    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.voltage_v = valid ? voltage_v : NAN;
    s_snapshot.current_ma = valid ? current_ma : NAN;
    portEXIT_CRITICAL(&s_snapshot_mux);
}

static void update_retained_from_core(void) {
    /* Retain stable modes only, never asynchronous operations. Cold resets
     * invalidate RTC data; deep sleep restores WORKING or a stable blink phase. */
    s_retained.load.mode = s_core.load.state == LOAD_FSM_WORKING
                               ? LOAD_WORKING
                               : LOAD_IDLE;
    s_retained.charging = load_fsm_charging_sleepable(&s_core.load);
    if (s_retained.charging) {
        s_retained.charging_output_on = s_core.load.output_on;
        s_retained.charging_phase_us = s_core.load.charging_deadline_us;
        s_retained.charging_end_us = s_core.load.charging_end_us;
    }
    s_retained.next_periodic_us = s_next_periodic_us;
    s_retained.load.low_current_pending = s_core.load.low_current_pending;
    s_retained.load.low_current_since_us = s_core.load.low_current_since_us;

    s_retained.charging_low_pending = s_core.load.low_voltage_current_pending;
    s_retained.charging_low_since_us = s_core.load.low_voltage_current_since_us;

    s_retained.buzzer_low_pending = s_core.warning.low_pending;
    s_retained.buzzer_low_alerted = s_core.warning.low_alerted;
    s_retained.buzzer_low_since_us = s_core.warning.low_since_us;
}

static void log_transitions(load_fsm_state_t previous_load,
                            ble_fsm_state_t previous_ble) {
    if (previous_load != s_core.load.state) {
        ESP_LOGI(TAG, "load %s -> %s",
                 load_fsm_state_name(previous_load),
                 load_fsm_state_name(s_core.load.state));
    }
    if (previous_ble != s_core.ble.state) {
        ESP_LOGI(TAG, "ble %s -> %s",
                 ble_fsm_state_name(previous_ble),
                 ble_fsm_state_name(s_core.ble.state));
    }
}

static void process_event_locked(const runtime_event_t *event);

static void maybe_start_reed_probe_locked(void) {
    bool needed = s_core.load.state == LOAD_FSM_IDLE ||
                  s_core.load.state == LOAD_FSM_NEED_CHARGING ||
                  (s_core.load.state == LOAD_FSM_WORKING &&
                   (s_core.load.low_voltage_current_pending ||
                    s_core.load.low_current_pending));
    if (!s_reed_pin_ready || !needed || s_reed_detector.active || s_reed_detector.attempted) return;
    runtime_config_t config;
    runtime_config_get(&config);
    if (reed_detector_start(&s_reed_detector, false,
                            config.wheel_min_speed_deci_kmh,
                            config.wheel_circumference_mm,
                            esp_timer_get_time())) {
        reed_irq_set_enabled(true, s_reed_detector.generation);
    }
}

static void apply_commands_locked(const runtime_command_list_t *commands,
                                  int64_t now_us) {
    runtime_event_t follow_up[RUNTIME_COMMAND_MAX];
    uint8_t follow_up_count = 0;

    for (uint8_t i = 0; i < commands->count; ++i) {
        const runtime_command_t *command = &commands->items[i];
        if (command->kind == RCMD_LOAD_OUTPUT_ON ||
            command->kind == RCMD_LOAD_OUTPUT_OFF) {
            ESP_LOGI(TAG, "action load_output=%s op=%u",
                     command->bool_value ? "ON" : "OFF",
                     (unsigned)command->operation_id);
        }

        if (!action_executor_submit(command)) {
            ESP_LOGE(TAG, "action submit failed kind=%d op=%u",
                     (int)command->kind, (unsigned)command->operation_id);
            runtime_event_t failed = runtime_event_make(
                RTEVT_ACTION_FAILED, now_us);
            failed.monotonic_timestamp_us = esp_timer_get_time();
            failed.command_kind = (int32_t)command->kind;
            failed.bool_value = command->bool_value;
            failed.operation_id = command->operation_id;
            failed.request_id = command->request_id;
            failed.context = command->context;
            failed.error = RUNTIME_ERROR_ACTION_REJECTED;
            if (follow_up_count < RUNTIME_COMMAND_MAX) {
                follow_up[follow_up_count++] = failed;
            } else {
                ESP_LOGE(TAG, "action failure event capacity exhausted");
            }
        }
    }

    /* Report submission failures after submitting the remaining actions. */
    for (uint8_t i = 0; i < follow_up_count; ++i) {
        process_event_locked(&follow_up[i]);
    }
}

static void process_event_locked(const runtime_event_t *event) {
    int64_t now_us = event->timestamp_us > 0 ? event->timestamp_us
                                             : wall_time_us();

    int64_t monotonic_now_us = esp_timer_get_time();
    if (event->kind == RTEVT_REED_PULSE) {
        bool confirmed = reed_detector_pulse(
            &s_reed_detector, event->operation_id,
            event->monotonic_timestamp_us);
        if (!s_reed_detector.active) {
            reed_irq_set_enabled(false, s_reed_detector.generation);
        }
        if (confirmed) {
            runtime_event_t motion = runtime_event_make(
                RTEVT_WHEEL_MOTION_CONFIRMED, wall_time_us());
            motion.operation_id = s_reed_detector.generation;
            s_reed_publication_pending = true;
            if (!event_bus_publish(&motion)) {
                s_reed_publication_fault = true;
                ESP_LOGE(TAG, "motion event rejected; sleep remains blocked");
            }
            s_reed_publication_pending = false;
        }
        return;
    }

    if (event->kind == RTEVT_BLE_PAIR_TIMEOUT) {
        if (!pair_mode_is_active() ||
            event->request_id != pair_mode_deadline_ms()) {
            ESP_LOGI(TAG, "stale pair timeout request=%u deadline=%u",
                     (unsigned)event->request_id,
                     (unsigned)pair_mode_deadline_ms());
            return;
        }
        pair_mode_deactivate();
    }

    if ((event->kind == RTEVT_INA_SAMPLE_OK ||
         event->kind == RTEVT_INA_SAMPLE_FAILED) &&
        event->context == MEASURE_PERIODIC) {
        if (!s_periodic_pending ||
            event->request_id != s_periodic_request_id) {
            ESP_LOGD(TAG, "stale periodic sample request=%u",
                     (unsigned)event->request_id);
            return;
        }
        s_periodic_pending = false;
        s_boot_measurement_pending = false;
        bool valid = event->kind == RTEVT_INA_SAMPLE_OK;
        snapshot_set_measurement(valid, event->voltage_v, event->current_ma);
        if (valid && isfinite(event->voltage_v) &&
            event->voltage_v >= 0.0f) {
            s_retained.ina_voltage_v = event->voltage_v;
            s_retained.ina_voltage_valid = true;
        }
    } else if (event->kind == RTEVT_INA_SAMPLE_OK ||
               event->kind == RTEVT_INA_SAMPLE_FAILED) {
        bool accepted =
            runtime_measurement_matches(&s_core, event, monotonic_now_us) ||
            (s_core.load.state == LOAD_FSM_NEED_CHARGING &&
             s_core.load.charging_measure_pending &&
             event->context == MEASURE_NEED_CHARGING &&
             event->request_id == s_core.load.charging_request_id);
        if (accepted) {
            bool valid = event->kind == RTEVT_INA_SAMPLE_OK;
            snapshot_set_measurement(valid, event->voltage_v,
                                     event->current_ma);
            if (valid && isfinite(event->voltage_v) &&
                event->voltage_v >= 0.0f) {
                s_retained.ina_voltage_v = event->voltage_v;
                s_retained.ina_voltage_valid = true;
            }
        } else {
            ESP_LOGD(TAG, "stale measurement request=%u context=%d",
                     (unsigned)event->request_id, (int)event->context);
        }
    }

    refresh_configs();

    load_fsm_state_t previous_load = s_core.load.state;
    ble_fsm_state_t previous_ble = s_core.ble.state;

    runtime_command_list_t commands;
    runtime_command_list_init(&commands);
    runtime_core_step(&s_core, event, monotonic_now_us, &commands);
    if (event->kind == RTEVT_INA_SAMPLE_OK && event->context == MEASURE_PERIODIC &&
        s_core.charging_monitor.state == CHARGING_MONITOR_CONFIRMING &&
        s_next_periodic_us > now_us + PERIODIC_INTERVAL_US) {
        s_next_periodic_us = now_us + PERIODIC_INTERVAL_US;
    }
    if (s_reed_detector.active &&
        s_core.load.state != LOAD_FSM_IDLE &&
        s_core.load.state != LOAD_FSM_NEED_CHARGING &&
        !(s_core.load.state == LOAD_FSM_WORKING &&
          (s_core.load.low_voltage_current_pending ||
           s_core.load.low_current_pending))) {
        reed_detector_stop(&s_reed_detector);
        reed_irq_set_enabled(false, s_reed_detector.generation);
    }

    log_transitions(previous_load, previous_ble);

    if (event->kind == RTEVT_SLEEP_ABORTED) {
        sleep_request_set(false);
        ESP_LOGI(TAG, "sleep request aborted");
    }
    if (event->kind == RTEVT_ACTION_FAILED &&
        event->command_kind == RCMD_ENTER_DEEP_SLEEP) {
        sleep_request_set(false);
    }

    /* Pairing mode has no meaning once the radio is fully off. */
    if (s_core.ble.state == BLE_FSM_OFF && pair_mode_is_active()) {
        pair_mode_deactivate();
    }

    update_retained_from_core();
    snapshot_update_load();
    apply_commands_locked(&commands, now_us);
    update_retained_from_core();
    snapshot_update_load();
    /* Publish from the 1 Hz periodic cycle only. Deadline checks and action
     * events can arrive every few milliseconds and must not flood BLE. */
}

static void handle_pair_button_locked(int64_t wall_us, int64_t monotonic_us) {
    bool edge = take_pair_button_press();
    bool down = gpio_get_level(PAIR_BUTTON_GPIO) == PAIR_BUTTON_ACTIVE_LEVEL;
    pair_button_action_t action = pair_button_step(&s_pair_button, edge, down, monotonic_us);
    if (action == PAIR_BUTTON_NONE) return;

    if (action == PAIR_BUTTON_WINDOW) {
        ESP_LOGI(TAG, "SW2 released action=ble_window");
        /* Leave a connected exchange alone. Otherwise a tap requests MAIN,
         * even when a previous long press is still advertising PAIR. */
        bool cancel_pairing = s_core.ble.state != BLE_FSM_CONNECTED && pair_mode_is_active();
        if (cancel_pairing) pair_mode_deactivate();
        runtime_event_t event = runtime_event_make(RTEVT_BLE_WINDOW_REQUEST, wall_us);
        process_event_locked(&event);
        if (cancel_pairing && s_core.ble.state == BLE_FSM_ADVERTISING) {
            runtime_event_t refresh = runtime_event_make(RTEVT_BLE_ADV_REFRESH, wall_us);
            process_event_locked(&refresh);
        }
        return;
    }

    if (action == PAIR_BUTTON_FACTORY_RESET) {
        ESP_LOGI(TAG, "SW2 released action=factory_reset");
        esp_err_t err = runtime_config_reset_defaults();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "global reset: config defaults not saved: %s", esp_err_to_name(err));
        }
        s_core.warning = (voltage_warning_t){0};
    } else {
        ESP_LOGI(TAG, "SW2 released action=reset_trust");
    }
    trust_reset();
    if (!pair_mode_activate()) {
        ESP_LOGW(TAG, "pairing mode activation failed");
    }
    runtime_event_t event = runtime_event_make(RTEVT_BLE_PAIRING_REQUEST, wall_us);
    process_event_locked(&event);
}

static void thermal_press_locked(int64_t now_us) {
    runtime_event_t event = runtime_event_make(
        RTEVT_THERMAL_BUTTON_PRESSED, now_us);
    load_runtime_snapshot_t snapshot;
    load_runtime_get_snapshot(&snapshot);
    event.voltage_v = s_retained.ina_voltage_valid
                          ? s_retained.ina_voltage_v
                          : snapshot.voltage_v;
    process_event_locked(&event);
}

static void sample_and_publish_locked(int64_t now_us) {
    if (!s_periodic_pending) {
        runtime_command_t request = runtime_command_make(RCMD_INA_REQUEST, 0);
        request.request_id = runtime_event_next_id();
        request.context = MEASURE_PERIODIC;
        s_periodic_pending = true;
        s_periodic_deadline_us = esp_timer_get_time() + INA_MEASURE_TIMEOUT_US;
        s_periodic_request_id = request.request_id;
        if (!action_executor_submit(&request)) {
            ESP_LOGW(TAG, "periodic INA request not submitted");
            runtime_event_t failed = runtime_event_make(
                RTEVT_INA_SAMPLE_FAILED, now_us);
            failed.request_id = request.request_id;
            failed.context = MEASURE_PERIODIC;
            failed.error = RUNTIME_ERROR_ACTION_REJECTED;
            process_event_locked(&failed);
        }
    }

    if (now_us >= s_next_metrics_us) {
        s_next_metrics_us = now_us + PERIODIC_INTERVAL_US;
        gap_publish_metrics();
    }
}

static void periodic_cycle_locked(int64_t now_us) {
    runtime_config_t config;
    runtime_config_get(&config);
    const load_policy_t policy = {
        .button_delta_c = (float)config.button_delta_deci_c / 10.0f,
        .idle_current_ma = (float)config.idle_current_ma,
        .idle_timeout_us = (int64_t)config.idle_timeout_s * 1000000LL,
        .require_new_press = true,
    };

    float temperature = ntc_read_celsius();

    bool pressed = load_state_update_button(&s_retained.load, &policy,
                                            temperature);
    snapshot_set_temperature(temperature);

    esp_err_t led_err = gpio_set_level(
        BUTTON_LED_GPIO, s_retained.load.button_was_pressed ? 0 : 1);
    if (led_err != ESP_OK) {
        ESP_LOGW(TAG, "button LED set failed: %s", esp_err_to_name(led_err));
    }

    if (pressed) thermal_press_locked(now_us);

    sample_and_publish_locked(now_us);
}

static void maybe_request_sleep_locked(int64_t now_us) {
    if (sleep_request_get()) return;

    if (s_boot_measurement_pending) {
        if (now_us - s_boot_started_us < BOOT_MEASUREMENT_TIMEOUT_US) return;
        ESP_LOGW(TAG, "boot measurement timeout; allowing sleep");
        s_boot_measurement_pending = false;
    }

    if (event_bus_pending() != 0) return;

    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    power_sleep_block_reason_t reason =
        power_manager_sleep_block_reason(&snapshot);
    if (reason != POWER_SLEEP_ALLOWED) return;

    runtime_command_t command = runtime_command_make(
        RCMD_ENTER_DEEP_SLEEP, 0);
    if (action_executor_submit(&command)) {
        sleep_request_set(true);
        ESP_LOGI(TAG, "sleep requested");
    } else {
        ESP_LOGW(TAG, "sleep command not submitted");
    }
}

static void scheduler_locked(int64_t wall_now_us, int64_t monotonic_now_us) {
    handle_pair_button_locked(wall_now_us, monotonic_now_us);

    if (s_periodic_pending && monotonic_now_us >= s_periodic_deadline_us) {
        runtime_event_t failed = runtime_event_make(RTEVT_INA_SAMPLE_FAILED, wall_now_us);
        failed.context = MEASURE_PERIODIC;
        failed.request_id = s_periodic_request_id;
        failed.monotonic_timestamp_us = monotonic_now_us;
        failed.error = ESP_ERR_TIMEOUT;
        process_event_locked(&failed);
    }
    if (!s_cycle_active && !sleep_request_get() && wall_now_us >= s_next_periodic_us) {
        s_cycle_active = true;
        s_reed_detector.attempted = false;
        periodic_cycle_locked(wall_now_us);
    }

    if (monotonic_now_us >= s_next_deadline_us) {
        s_next_deadline_us = monotonic_now_us + DEADLINE_CHECK_INTERVAL_US;
        runtime_event_t event = runtime_event_make(RTEVT_DEADLINE_CHECK,
                                                   wall_now_us);
        event.bool_value = action_executor_restoring();
        event.monotonic_timestamp_us = monotonic_now_us;
        process_event_locked(&event);
    }

    if (monotonic_now_us >= s_next_reed_deadline_check_us) {
        s_next_reed_deadline_check_us =
            monotonic_now_us + REED_DEADLINE_CHECK_INTERVAL_US;
        if (s_reed_detector.active &&
            monotonic_now_us >= s_reed_detector.deadline_us) {
            reed_irq_set_enabled(false, s_reed_detector.generation);
            if (event_bus_pending() != 0) {
                reed_irq_set_enabled(true, s_reed_detector.generation);
            } else {
                if (reed_detector_expire(&s_reed_detector, monotonic_now_us)) {
                    runtime_event_t stopped = runtime_event_make(
                        RTEVT_WHEEL_STOP_CONFIRMED, wall_now_us);
                    process_event_locked(&stopped);
                }
            }
        }
    }

    // Finish the current sample and at most one wheel observation before
    // deciding on sleep. Dispatch events and deadlines throughout the wait.
    if (s_cycle_active) {
        if (s_periodic_pending) return;
        maybe_start_reed_probe_locked();
        if (s_reed_detector.active) {
            // A slow wheel observation can exceed the charging monitor's
            // freshness window. Service INA and BLE without restarting the cycle.
            if (wall_now_us >= s_next_metrics_us) sample_and_publish_locked(wall_now_us);
            return;
        }

        runtime_config_t config;
        runtime_config_get(&config);
        s_cycle_active = false;
        s_next_periodic_us = wall_now_us + (int64_t)config.tick_ms * 1000LL;
        maybe_request_sleep_locked(wall_now_us);
    } else if (s_core.load.state == LOAD_FSM_NEED_CHARGING &&
               load_fsm_charging_sleepable(&s_core.load)) {
        // A blink deadline can wake us before the next complete cycle.
        maybe_request_sleep_locked(wall_now_us);
    }
}

void load_runtime_sleep_attempt_finished(void) {
    sleep_request_set(false);
}

static bool emergency_on(esp_err_t cause) {
    ESP_LOGE(TAG, "load restore failed: %s", esp_err_to_name(cause));
    esp_err_t err = load_output_restore(true);
    if (err != ESP_OK) ESP_LOGE(TAG, "emergency ON failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

/* Before dispatch starts or under the sleep gate, where publication is closed. */
static void report_restore_failure(bool confirmed) {
    runtime_event_t event = runtime_event_make(RTEVT_LOAD_RESTORE_FAILED, wall_time_us());
    event.bool_value = confirmed;
    runtime_command_list_t commands = {0};
    load_fsm_step(&s_core.load, &event, &s_load_config, event.timestamp_us, &commands);
}

void load_runtime_init(void) {
    s_valid_rtc = retained_init(esp_reset_reason());
    bool restored_working = s_retained.load.mode == LOAD_WORKING;
    bool restored_charging = s_retained.charging;
    esp_err_t output_err = ESP_OK;
    if (s_valid_rtc) {
        output_err = load_output_restore(
            restored_charging ? s_retained.charging_output_on : restored_working);
    }
    bool recovered = output_err != ESP_OK && emergency_on(output_err);

    const gpio_config_t led = {
        .pin_bit_mask = 1ULL << BUTTON_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    require_boot_ok(gpio_set_level(BUTTON_LED_GPIO,
                                   s_retained.load.button_was_pressed ? 0 : 1),
                    "button LED level");

    require_boot_ok(gpio_config(&led), "button LED configuration");
    require_boot_ok(gpio_hold_dis(BUTTON_LED_GPIO), "button LED release");

    bool reed_pin_ready =
        GPIO_IS_VALID_GPIO(BOARD_REED_SWITCH_GPIO) &&
        BOARD_REED_SWITCH_GPIO != GPIO_NUM_0 &&
        BOARD_REED_SWITCH_GPIO != BOARD_TEMP_EXCITE_GPIO &&
        BOARD_REED_SWITCH_GPIO != BUTTON_LED_GPIO &&
        BOARD_REED_SWITCH_GPIO != BOARD_BUZZER_GPIO &&
        BOARD_REED_SWITCH_GPIO != SHARED_I2C_SDA_GPIO &&
        BOARD_REED_SWITCH_GPIO != SHARED_I2C_SCL_GPIO &&
        BOARD_REED_SWITCH_GPIO != BOARD_LOAD_GPIO &&
        BOARD_REED_SWITCH_GPIO != PAIR_BUTTON_GPIO;
    if (!reed_pin_ready) {
        ESP_LOGE(TAG, "reed switch GPIO assignment is invalid or conflicts");
    }

    const gpio_config_t pair_button = {
        .pin_bit_mask = 1ULL << PAIR_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    require_boot_ok(gpio_config(&pair_button), "pair button configuration");
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_ERR_INVALID_STATE) {
        require_boot_ok(isr_err, "GPIO ISR service");
    }
    require_boot_ok(gpio_isr_handler_add(PAIR_BUTTON_GPIO, pair_button_isr, NULL),
                    "pair button ISR");
    if (reed_pin_ready) {
        const gpio_config_t reed_input = {
            .pin_bit_mask = 1ULL << BOARD_REED_SWITCH_GPIO,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        esp_err_t reed_err = gpio_config(&reed_input);
        if (reed_err == ESP_OK) {
            reed_err = gpio_isr_handler_add(BOARD_REED_SWITCH_GPIO,
                                            reed_switch_isr, NULL);
        }
        if (reed_err != ESP_OK) {
            ESP_LOGE(TAG, "reed switch GPIO setup failed: %s",
                     esp_err_to_name(reed_err));
            reed_pin_ready = false;
        }
    }

    if (gpio_get_level(PAIR_BUTTON_GPIO) == PAIR_BUTTON_ACTIVE_LEVEL) {
        portENTER_CRITICAL(&s_pair_button_mux);
        s_pair_button_irq_pending = true;
        portEXIT_CRITICAL(&s_pair_button_mux);
    }

    refresh_configs();

    if (!event_bus_init() || !action_executor_init()) {
        ESP_LOGE(TAG, "runtime infrastructure initialization failed");
        abort();
    }

    runtime_core_init(
        &s_core, &s_load_config, &s_buzzer_config, &s_ble_config,
        restored_working,
        restored_working && s_retained.load.low_current_pending,
        s_retained.load.low_current_since_us,
        s_retained.buzzer_low_pending, s_retained.buzzer_low_alerted,
        s_retained.buzzer_low_since_us);
    buzzer_init_or_abort(&s_core.buzzer);
    load_fsm_restore_charging_confirmation(
        &s_core.load, s_retained.charging_low_pending,
        s_retained.charging_low_since_us);

    if (restored_charging) {
        load_fsm_restore_charging(&s_core.load, s_retained.charging_output_on,
                                   s_retained.charging_phase_us,
                                   s_retained.charging_end_us);
    }
    if (output_err != ESP_OK) {
        report_restore_failure(recovered);
        restored_charging = false;
        restored_working = recovered;
    }
    s_reed_pin_ready = reed_pin_ready;
    s_cycle_active = false;
    s_next_metrics_us = 0;

    reed_detector_stop(&s_reed_detector);
    reed_irq_set_enabled(false, s_reed_detector.generation);

    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot.load_state = restored_charging ? LOAD_NEED_CHARGING :
        (restored_working ? LOAD_WORKING : LOAD_IDLE);
    s_snapshot.button_pressed =
        s_retained.load.button_was_pressed ? 1U : 0U;
    s_snapshot.temperature_c = NAN;
    s_snapshot.voltage_v = NAN;
    s_snapshot.current_ma = NAN;
    portEXIT_CRITICAL(&s_snapshot_mux);

    s_boot_measurement_pending = !restored_charging;
    s_boot_started_us = wall_time_us();
    s_next_periodic_us = restored_charging ? s_retained.next_periodic_us : 0;
    s_next_deadline_us = 0;
    s_next_reed_deadline_check_us =
        s_reed_detector.active ? esp_timer_get_time() : 0;
    s_reed_publication_fault = false;
    s_reed_publication_pending = false;

    ESP_LOGI(TAG, "restored load=%s button=%d",
             restored_working ? "WORKING" : "IDLE",
             (int)s_retained.load.button_was_pressed);
}

void load_runtime_task(void *arg) {
    (void)arg;
    bool first_pass = true;
    const esp_reset_reason_t reset = esp_reset_reason();

    for (;;) {
        if (!event_bus_lock_dispatch(DISPATCH_LOCK_TIMEOUT_MS)) {
            /* The action executor is evaluating/entering Deep Sleep.  Hold
             * the event until the dispatcher lock is available again. */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        runtime_event_kind_t boot = runtime_take_boot_event(&first_pass, reset, s_valid_rtc);
        if (boot != RTEVT_NONE) {
            runtime_event_t event = runtime_event_make(boot, wall_time_us());
            process_event_locked(&event);
        }
        if (event_bus_delivery_faulted() && !s_event_bus_fault_reported) {
            s_event_bus_fault_reported = true;
            ESP_LOGW(TAG, "event bus dropped an event; deadlines remain active");
        }

        runtime_event_t pending_event;
        unsigned processed = 0;
        if (event_bus_receive(&pending_event, DISPATCH_RECEIVE_TIMEOUT_MS)) {
            process_event_locked(&pending_event);
            ++processed;
        }
        while (processed < DISPATCH_EVENT_BATCH_MAX &&
               event_bus_receive(&pending_event, 0)) {
            process_event_locked(&pending_event);
            ++processed;
        }
        if (event_bus_pending() == 0 && gap_take_pending_disconnect(&pending_event)) {
            process_event_locked(&pending_event);
        }
        scheduler_locked(wall_time_us(), esp_timer_get_time());
        event_bus_unlock_dispatch();
    }
}

void load_runtime_get_snapshot(load_runtime_snapshot_t *out) {
    if (!out) return;
    portENTER_CRITICAL(&s_snapshot_mux);
    *out = s_snapshot;
    portEXIT_CRITICAL(&s_snapshot_mux);
}

void load_runtime_get_power_snapshot(power_snapshot_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    out->ble_state = s_core.ble.state;
    out->load_state = s_core.load.state;
    runtime_config_t config;
    runtime_config_get(&config);
    out->prevent_sleep_while_working = config.prevent_sleep_while_working;
    out->buzzer_state = buzzer_fsm_state(&s_core.buzzer);
    out->charging_detection_pending =
        s_core.charging_monitor.state == CHARGING_MONITOR_CONFIRMING;
    out->charging_sleepable = load_fsm_charging_sleepable(&s_core.load);
    out->action_pending = action_executor_pending() > 0 || s_periodic_pending ||
                          s_core.startup.request_id || s_core.shutdown.request_id;
    out->event_pending = event_bus_pending() > 0;
    out->critical_pending = s_pair_button.active || pair_button_irq_pending() ||
                            s_boot_measurement_pending ||
                            s_reed_publication_pending ||
                            s_reed_publication_fault ||
                            event_bus_delivery_faulted();
    out->reed_detection_pending = s_reed_detector.active ||
                                  s_reed_publication_pending;
}

static int64_t sleep_wake_time_us(int64_t now_us, uint32_t interval_ms) {
    int64_t wake_us = now_us + (int64_t)interval_ms * 1000LL;
    if (s_core.load.state == LOAD_FSM_NEED_CHARGING && s_next_periodic_us < wake_us) {
        wake_us = s_next_periodic_us;
    }
    return power_manager_next_wake(&s_core.load, now_us, wake_us);
}

static bool sleep_op(const char *name, esp_err_t err) {
    if (err == ESP_OK) return true;
    ESP_LOGE(TAG, "%s failed: %s", name, esp_err_to_name(err));
    return false;
}

static void latch_pair_press(void) {
    portENTER_CRITICAL(&s_pair_button_mux);
    s_pair_button_irq_pending = true;
    portEXIT_CRITICAL(&s_pair_button_mux);
}

static bool sample_pair_button(void) {
    if (gpio_get_level(PAIR_BUTTON_GPIO) != PAIR_BUTTON_ACTIVE_LEVEL) return false;
    latch_pair_press();
    return true;
}

static bool restore_pair_button(void) {
    bool ok = true;
    if (s_gpio_source_pending) {
        esp_err_t err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        s_gpio_source_pending = err != ESP_OK && err != ESP_ERR_INVALID_STATE;
        ok = sleep_op("esp_sleep_disable_wakeup_source", err);
    }
    if (s_pin_wakeup_pending) {
        s_pin_wakeup_pending = !sleep_op("gpio_wakeup_disable",
                                       gpio_wakeup_disable(PAIR_BUTTON_GPIO));
        if (s_pin_wakeup_pending) ok = false;
    }
    if (!sleep_op("gpio_set_intr_type", gpio_set_intr_type(
                      PAIR_BUTTON_GPIO, GPIO_INTR_NEGEDGE)) ||
        !sleep_op("gpio_intr_enable", gpio_intr_enable(PAIR_BUTTON_GPIO))) {
        ok = false;
    }
    sample_pair_button();
    s_pair_cleanup_pending = !ok;
    return ok;
}

static bool sleep_cancelled(void) {
    return sample_pair_button() || pair_button_irq_pending() ||
           event_bus_pending() != 0 || event_bus_sleep_abort_requested();
}

static bool light_sleep_until(int64_t wake_us) {
    if (!sleep_op("gpio_intr_disable", gpio_intr_disable(PAIR_BUTTON_GPIO))) {
        sample_pair_button();
        s_pair_cleanup_pending = true;
        return false;
    }
    s_pin_wakeup_pending = true;
    bool ok = sleep_op("gpio_wakeup_enable",
                       gpio_wakeup_enable(PAIR_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL));
    if (ok) {
        s_gpio_source_pending = true;
        ok = sleep_op("esp_sleep_enable_gpio_wakeup", esp_sleep_enable_gpio_wakeup());
    }
    int64_t remaining = wake_us - wall_time_us();
    bool woke = ok && remaining > 0 &&
                sleep_op("timer wakeup", esp_sleep_enable_timer_wakeup(remaining)) &&
                !sleep_cancelled() &&
                sleep_op("esp_light_sleep_start", esp_light_sleep_start());
    if (woke && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO) {
        latch_pair_press();
    }
    sample_pair_button();
    return restore_pair_button() && woke;
}

bool load_runtime_prepare_sleep(void) {
    if (s_pair_cleanup_pending &&
        (!sleep_op("gpio_intr_disable", gpio_intr_disable(PAIR_BUTTON_GPIO)) ||
         !restore_pair_button())) return false;
    if (s_pair_button.active || sample_pair_button() || pair_button_irq_pending()) {
        ESP_LOGI(TAG, "sleep aborted: pair button activity");
        return false;
    }

    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    if (!power_manager_can_sleep(&snapshot) || event_bus_sleep_abort_requested()) {
        ESP_LOGW(TAG, "sleep aborted: runtime state changed");
        return false;
    }

    runtime_config_t config;
    runtime_config_get(&config);
    int64_t now_us = wall_time_us();
    if (sleep_wake_time_us(now_us, config.sleep_ms) <= now_us) return false;

    /* The executor serializes this with all samples under the sleep gate. */
    esp_err_t err = ina226_shutdown();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "INA226 shutdown unconfirmed: %s", esp_err_to_name(err));
    }
    if (sleep_cancelled()) return false;
    now_us = wall_time_us();
    int64_t wake_us = sleep_wake_time_us(now_us, config.sleep_ms);
    if (wake_us <= now_us) return false; /* Dispatch overdue work first. */
    update_retained_from_core();
    uint64_t sleep_us = (uint64_t)(wake_us - now_us);
    err = esp_sleep_enable_timer_wakeup(sleep_us);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "timer wakeup config failed: %s",
                 esp_err_to_name(err));
        return false;
    }

    bool woke = false;
    if (sleep_op("load_output_hold", load_output_hold()) &&
        sleep_op("aux_outputs_hold", aux_outputs_hold()) && !sleep_cancelled()) {
        if (config.sleep_type == SLEEP_TYPE_LIGHT) {
            woke = light_sleep_until(wake_us);
            if (woke && s_core.load.state != LOAD_FSM_NEED_CHARGING)
                s_next_periodic_us = 0;
        } else {
            ESP_LOGI(TAG, "entering deep sleep for %u ms", (unsigned)(sleep_us / 1000ULL));
            esp_deep_sleep_start();
            ESP_LOGE(TAG, "deep sleep returned unexpectedly");
        }
    }

    /* Even a failed hold may already have latched one pin. */
    err = load_output_restore(s_core.load.output_on);
    if (!sleep_op("aux_outputs_release", aux_outputs_release())) woke = false;
    if (err != ESP_OK) {
        report_restore_failure(emergency_on(err));
        return false;
    }
    return woke;
}
