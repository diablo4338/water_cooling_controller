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

/* Seed private RTC data and inspect button history without production hooks. */
#include "load_runtime.c"
#include "ntc_conversion.h"

_Static_assert(SHARED_I2C_SDA_GPIO == 5 && SHARED_I2C_SCL_GPIO == 6, "INA226 bus");
_Static_assert(BOARD_REED_SWITCH_GPIO == 18, "J5 input");
_Static_assert(BOARD_TEMP_EXCITE_GPIO == 2, "Q6 gate");

#ifndef NDEBUG
#error "Run boot failure tests with assertions disabled"
#endif

void app_main(void);
enum failure {
    NONE, ISR_ALREADY_INSTALLED, PAIRED, FULL_BUS, OUTPUT_RECOVER, OUTPUT_FAIL, INVALID_RTC,
    BAD_HISTORY, RESUME_IDLE, RESUME_WORKING, RESUME_CHARGING, RESUME_CHARGING_ON,
    RESUME_IDLE_FAIL, OTHER_RESET, PANIC_RECOVER, PANIC_FAIL,
    NVS, LED_CONFIG, LED_LEVEL, BUTTON_CONFIG,
    ISR_SERVICE, ISR_HANDLER, EVENT_BUS, EXECUTOR, I2C, TERM_TIMER, PAIR_TIMER
};
static enum failure failure;
static bool runtime_created;
static esp_reset_reason_t reset_reason;
static unsigned attempts, reboot_events, restores, startup_samples;
static uint32_t pending_load;
static bool retry_tick;
esp_timer_handle_t g_term_timer, g_pair_timer;

static unsigned locks, passes, receives, starts, on, activations, power_events, presses;
static bool locked, pairing;
static int led;
#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); _exit(3); } } while (0)

esp_reset_reason_t esp_reset_reason(void) {
    if (failure >= INVALID_RTC && failure <= RESUME_IDLE_FAIL) return ESP_RST_DEEPSLEEP;
    if (failure == OTHER_RESET) return reset_reason;
    if (failure == PANIC_RECOVER || failure == PANIC_FAIL) return ESP_RST_PANIC;
    return ESP_RST_POWERON;
}
static unsigned preloaded, outputs, released;
esp_err_t nvs_flash_init(void) {
    REQUIRE(released == ((1U << 7) | (1U << 2)));
    return failure == NVS ? ESP_FAIL : ESP_OK;
}
esp_err_t gpio_hold_dis(gpio_num_t pin) {
    REQUIRE(outputs & (1U << pin));
    released |= 1U << pin;
    return ESP_OK;
}
esp_err_t shared_i2c_bus_init(void) { return failure == I2C ? ESP_FAIL : ESP_OK; }
esp_err_t load_output_restore(bool enabled) {
    REQUIRE(failure >= RESUME_IDLE && failure <= RESUME_IDLE_FAIL);
    REQUIRE(enabled == (failure == RESUME_WORKING || failure == RESUME_CHARGING_ON ||
                        attempts != 0));
    ++attempts;
    if (failure == RESUME_IDLE_FAIL && attempts == 1) return ESP_FAIL;
    return ESP_OK;
}
esp_err_t load_output_set(bool enabled) { _exit(7); }

esp_err_t gpio_config(const gpio_config_t *config) {
    REQUIRE(!(config->pin_bit_mask & ((1U << 1) | (1U << 4))));
    if (config->mode == GPIO_MODE_OUTPUT) {
        REQUIRE((preloaded & config->pin_bit_mask) == config->pin_bit_mask);
        outputs |= config->pin_bit_mask;
    }
    if (failure == LED_CONFIG && config->pin_bit_mask == (1ULL << GPIO_NUM_8))
        return ESP_FAIL;
    if (failure == BUTTON_CONFIG && config->pin_bit_mask == (1ULL << GPIO_NUM_3))
        return ESP_FAIL;
    return ESP_OK;
}

esp_err_t gpio_set_level(gpio_num_t pin, int level) {
    REQUIRE(pin != 1 && pin != 4);
    if (pin != BUTTON_LED_GPIO) REQUIRE(level == (pin == GPIO_NUM_2));
    preloaded |= 1U << pin;
    if (pin == BUTTON_LED_GPIO) led = !level;
    return failure == LED_LEVEL && pin == GPIO_NUM_8 ? ESP_FAIL : ESP_OK;
}
static bool sw2_down;
static unsigned trust_resets, config_resets;
static bool testing_sw2;
int gpio_get_level(gpio_num_t pin) { return !(pin == PAIR_BUTTON_GPIO && sw2_down); }
esp_err_t gpio_install_isr_service(int flags) {
    if (failure == ISR_ALREADY_INSTALLED) return ESP_ERR_INVALID_STATE;
    return failure == ISR_SERVICE ? ESP_FAIL : ESP_OK;
}
esp_err_t gpio_isr_handler_add(gpio_num_t pin, void (*handler)(void *), void *arg) {
    return failure == ISR_HANDLER && pin == GPIO_NUM_3 ? ESP_FAIL : ESP_OK;
}

bool event_bus_init(void) { return failure != EVENT_BUS; }
bool event_bus_publish_isr(const runtime_event_t *event) { return true; }
bool action_executor_init(void) { return failure != EXECUTOR; }
static int64_t clock_us = 1;
int64_t esp_timer_get_time(void) { return clock_us; }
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
static runtime_config_t settings;
void runtime_config_get(runtime_config_t *config) { *config = settings; }
void fsm_reset(void) {}
void nvs_load_or_empty(void) {}
void ecdh_init(void) {}
void pair_mode_init(void) {}
void gap_init(void) {}
void term_cb(void *arg) {}
void pair_timeout_cb(void *arg) {}
void vTaskDelay(TickType_t ticks) { REQUIRE(locks == 1 && !locked && !power_events && !reboot_events); }
bool event_bus_lock_dispatch(uint32_t timeout_ms) {
    REQUIRE(!locked);
    locked = ++locks > 1;
    return locked;
}
bool event_bus_delivery_faulted(void) { return failure == FULL_BUS; }
size_t event_bus_pending(void) { return failure == FULL_BUS ? EVENT_BUS_DEPTH - receives : 0; }
bool event_bus_publish(const runtime_event_t *event) { _exit(4); }
bool event_bus_receive(runtime_event_t *event, uint32_t timeout_ms) {
    REQUIRE(locked);
    if (!receives) {
        bool resume = failure >= RESUME_IDLE && failure <= RESUME_IDLE_FAIL;
        REQUIRE(power_events == (esp_reset_reason() == ESP_RST_POWERON));
        REQUIRE(reboot_events == (!resume && !power_events));
        REQUIRE(!presses && !led && !s_retained.load.button_was_pressed);
        REQUIRE(!s_retained.load.temperature_count);
        REQUIRE(on == power_events && starts == power_events && restores == reboot_events);
        REQUIRE(!activations && !pairing);
        REQUIRE(attempts == (failure == RESUME_IDLE_FAIL ? 2 : resume ? 1 : 0));
        if (power_events) {
            REQUIRE(s_core.load.state == LOAD_FSM_STARTING);
        } else if (reboot_events) {
            REQUIRE(!s_core.load.output_on && pending_load);
        } else if (failure == RESUME_IDLE) {
            REQUIRE(s_core.load.state == LOAD_FSM_IDLE && !s_core.load.output_on);
        } else if (failure == RESUME_CHARGING || failure == RESUME_CHARGING_ON) {
            REQUIRE(s_core.load.state == LOAD_FSM_NEED_CHARGING);
            REQUIRE(s_core.load.output_on == (failure == RESUME_CHARGING_ON));
            REQUIRE(s_core.load.charging_deadline_us == INT64_MAX);
        } else {
            REQUIRE(s_core.load.state == LOAD_FSM_WORKING && s_core.load.output_on);
        }
    }
    ++receives;
    if (retry_tick) {
        retry_tick = false;
        *event = runtime_event_make(RTEVT_DEADLINE_CHECK, s_core.load.action_deadline_us);
        return true;
    }
    if (pending_load && failure != FULL_BUS) {
        bool fail = failure == OUTPUT_FAIL || failure == PANIC_FAIL ||
                    (failure == OUTPUT_RECOVER && on == 1) ||
                    (failure == PANIC_RECOVER && restores == 1);
        *event = runtime_event_make(fail ? RTEVT_LOAD_GPIO_FAILED : RTEVT_LOAD_GPIO_APPLIED,
                                    wall_time_us());
        event->operation_id = pending_load;
        event->bool_value = true;
        pending_load = 0;
        retry_tick = fail && failure == PANIC_RECOVER;
        return true;
    }
    if (failure != FULL_BUS) return false;
    *event = runtime_event_make(RTEVT_WHEEL_MOTION_CONFIRMED, wall_time_us());
    return true;
}
void event_bus_unlock_dispatch(void) {
    REQUIRE(locked);
    locked = false;
    if (++passes == 2) {
        REQUIRE(locks == 3 && starts == power_events);
        REQUIRE(power_events == (esp_reset_reason() == ESP_RST_POWERON));
        REQUIRE(reboot_events == (failure == INVALID_RTC || failure == BAD_HISTORY ||
                                  failure == OTHER_RESET || failure == PANIC_RECOVER ||
                                  failure == PANIC_FAIL));
        REQUIRE(restores == reboot_events + (failure == PANIC_RECOVER || failure == OUTPUT_FAIL));
        REQUIRE(startup_samples == (power_events && failure != FULL_BUS && failure != OUTPUT_FAIL));
        if (failure == OUTPUT_FAIL || failure == PANIC_FAIL) {
            REQUIRE(s_core.load.state == LOAD_FSM_ERROR && s_core.load.action_deadline_us);
        } else if (reboot_events || (power_events && failure != FULL_BUS)) {
            REQUIRE(s_core.load.state == LOAD_FSM_WORKING && s_core.load.output_on);
        }
        if (esp_reset_reason() != ESP_RST_POWERON) {
            REQUIRE(!activations && !pairing && s_core.ble.state == BLE_FSM_OFF);
            REQUIRE(!s_core.buzzer.operation_id && s_core.buzzer.state == BUZZER_FSM_IDLE);
        }
        REQUIRE(presses == (failure == NONE));
        if (failure == NONE) REQUIRE(led && s_retained.load.button_was_pressed);
        _exit(0);
    }
    if (failure == NONE) {
        /* Supply a baseline for a real rising edge on the next poll. */
        s_retained.load.temperature_count = 5;
        /* Complete the simulated first conversion before the next cycle. */
        s_periodic_pending = false;
        s_cycle_active = false;
        s_next_periodic_us = 0;
    }
}
void __real_runtime_core_step(runtime_core_t *, const runtime_event_t *, int64_t,
                              runtime_command_list_t *);
void __wrap_runtime_core_step(runtime_core_t *core, const runtime_event_t *event,
                              int64_t now, runtime_command_list_t *commands) {
    REQUIRE(locked);
    if (event->kind == RTEVT_UNRECOGNIZED_REBOOT || event->kind == RTEVT_POWER_ON) {
        REQUIRE(!receives && !passes && !power_events && !reboot_events && !attempts);
        REQUIRE(core->load.state == LOAD_FSM_IDLE && !core->load.output_on);
    }
    if (event->kind == RTEVT_UNRECOGNIZED_REBOOT) ++reboot_events;
    if (event->kind == RTEVT_POWER_ON) {
        REQUIRE(!receives && !passes && !power_events && !event->voltage_v);
        ++power_events;
    }
    if (event->kind == RTEVT_THERMAL_BUTTON_PRESSED) {
        REQUIRE(passes == 1 && led && s_retained.load.button_was_pressed);
        ++presses;
    }
    __real_runtime_core_step(core, event, now, commands);
}
bool action_executor_restoring(void) { return false; }
size_t action_executor_pending(void) { return 0; }
bool action_executor_submit(const runtime_command_t *command) {
    if (command->kind == RCMD_LOAD_OUTPUT_OFF)
        REQUIRE(settings.prevent_sleep_while_working && s_core.load.state == LOAD_FSM_STOPPING);
    if (command->kind == RCMD_INA_REQUEST && command->context == MEASURE_STARTUP)
        ++startup_samples;
    if (command->kind == RCMD_LOAD_OUTPUT_RESTORE_ON || command->kind == RCMD_LOAD_OUTPUT_ON) {
        REQUIRE(!pending_load && command->bool_value && command->operation_id);
        pending_load = command->operation_id;
    }
    if (command->kind == RCMD_LOAD_OUTPUT_RESTORE_ON) ++restores;
    if (command->kind == RCMD_LOAD_OUTPUT_ON) ++on;
    if (command->kind == RCMD_BLE_START) ++starts;
    return true;
}
bool fsm_is_paired(void) { return failure == PAIRED; }
bool pair_mode_is_active(void) { return pairing; }
bool pair_mode_activate(void) { ++activations; pairing = true; return true; }
void pair_mode_deactivate(void) { pairing = false; }
uint32_t pair_mode_deadline_ms(void) { return 0; }
void trust_reset(void) { REQUIRE(testing_sw2); ++trust_resets; }
esp_err_t runtime_config_reset_defaults(void) { ++config_resets; return ESP_OK; }
bool gap_take_pending_disconnect(runtime_event_t *out) { return false; }
void gap_publish_metrics(void) {}
float ntc_read_celsius(void) { return failure == NONE && passes == 1 ? 25.0f : NAN; }

BaseType_t xTaskCreate(void (*task)(void *), const char *name, uint32_t stack,
                       void *arg, UBaseType_t priority, void *handle) {
    if (strcmp(name, "runtime") || runtime_created || failure >= NVS)
        _exit(2);
    runtime_created = true;
    task(arg);
    _exit(6);
}

static bool run_case(void) {
    pid_t pid = fork();
    if (!pid) {
        /* Supply a plausible stale OFF even on non-deep-sleep resets. */
        s_retained.magic = failure == INVALID_RTC ? 0 : RETAINED_MAGIC;
        s_retained.load.mode = failure == RESUME_WORKING ? LOAD_WORKING : LOAD_IDLE;
        if (failure == BAD_HISTORY) s_retained.load.temperature_count = 6;
        s_retained.charging = failure == RESUME_CHARGING || failure == RESUME_CHARGING_ON;
        s_retained.charging_output_on = failure == RESUME_CHARGING_ON;
        s_retained.charging_phase_us = s_retained.charging_end_us = INT64_MAX;
        app_main();
        _exit(1);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return false;
    bool passed = failure < NVS
        ? WIFEXITED(status) && WEXITSTATUS(status) == 0
        : WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    if (!passed) {
        fprintf(stderr, "boot case %d reset %d failed, status=%d\n",
                failure, esp_reset_reason(), status);
    }
    return passed;
}

static void test_cycle_sleep_policy(void) {
    failure = RESUME_IDLE;
    locked = true;
    settings = (runtime_config_t){.tick_ms = 250, .prevent_sleep_while_working = true,
        .idle_current_ma = 100, .idle_timeout_s = 1, .wheel_min_speed_deci_kmh = 100,
        .wheel_circumference_mm = 2220};
    runtime_core_init(&s_core, NULL, NULL, NULL, true, false, 0, false, false, 0);
    REQUIRE(buzzer_fsm_init(&s_core.buzzer, &buzzer_io));
    s_reed_pin_ready = true;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(s_cycle_active && s_periodic_pending && !sleep_request_get());
    runtime_event_t e = runtime_event_make(RTEVT_INA_SAMPLE_OK, clock_us);
    e.context = MEASURE_PERIODIC;
    e.request_id = s_periodic_request_id;
    e.voltage_v = 8;
    e.current_ma = 200;
    process_event_locked(&e);
    scheduler_locked(clock_us, clock_us);
    REQUIRE(!s_cycle_active && !sleep_request_get());
    REQUIRE(s_next_periodic_us == clock_us + 250000);
    clock_us = s_next_periodic_us - 1;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(!s_periodic_pending);
    ++clock_us;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(s_periodic_pending);
    e.current_ma = 25;
    e.request_id = s_periodic_request_id;
    e.timestamp_us = clock_us;
    process_event_locked(&e);
    scheduler_locked(clock_us, clock_us);
    REQUIRE(s_reed_detector.active && !sleep_request_get());
    clock_us = s_reed_detector.deadline_us;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(s_core.load.wheel_stopped && !sleep_request_get());
    clock_us = s_next_periodic_us;
    scheduler_locked(clock_us, clock_us);
    e.request_id = s_periodic_request_id;
    e.timestamp_us = clock_us;
    process_event_locked(&e);
    REQUIRE(s_core.load.state == LOAD_FSM_STOPPING && s_core.shutdown.request_id);
    runtime_event_t off = runtime_event_make(RTEVT_LOAD_GPIO_APPLIED, clock_us);
    off.operation_id = s_core.load.operation_id + 1;
    off.bool_value = false;
    process_event_locked(&off);
    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    REQUIRE(s_core.load.state == LOAD_FSM_STOPPING && !power_manager_can_sleep(&snapshot));
    off.operation_id = s_core.load.operation_id;
    process_event_locked(&off);
    load_runtime_get_power_snapshot(&snapshot);
    REQUIRE(s_core.load.state == LOAD_FSM_IDLE && !power_manager_can_sleep(&snapshot));
    e.operation_id = off.operation_id;
    e.context = MEASURE_SHUTDOWN;
    e.request_id = s_core.shutdown.request_id;
    e.timestamp_us = clock_us;
    process_event_locked(&e);
    scheduler_locked(clock_us, clock_us);
    REQUIRE(s_reed_detector.active && !sleep_request_get());
    clock_us = s_reed_detector.deadline_us;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(!s_reed_detector.active && sleep_request_get());
    sleep_request_set(false);
    s_reed_pin_ready = false;
    settings = (runtime_config_t){0};
    clock_us = 1;
}

static void test_charge_dispatch(void) {
    failure = RESUME_IDLE;
    locked = true;
    runtime_core_init(&s_core, NULL, NULL, NULL, false, false, 0, false, false, 0);
    REQUIRE(buzzer_fsm_init(&s_core.buzzer, &buzzer_io));
    runtime_event_t e = runtime_event_make(RTEVT_INA_SAMPLE_OK, clock_us);
    e.context = MEASURE_PERIODIC;
    e.current_ma = -2.0f;
    e.voltage_v = 7.5f;
    s_next_periodic_us = 5000000;
    s_periodic_pending = true;
    s_periodic_request_id = 1;
    e.request_id = 1;
    process_event_locked(&e);
    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    REQUIRE(snapshot.charging_detection_pending && !starts);
    REQUIRE(s_next_periodic_us == clock_us + PERIODIC_INTERVAL_US);
    clock_us = s_next_periodic_us;
    s_periodic_pending = true;
    s_periodic_request_id = 2;
    process_event_locked(&e); /* duplicate from previous request */
    REQUIRE(!starts && s_periodic_pending);
    e.request_id = 2;
    process_event_locked(&e);
    REQUIRE(starts == 1 && !activations && !s_periodic_pending);
    REQUIRE(s_core.ble.window_mode == BLE_WINDOW_HELD);
    s_periodic_pending = true;
    s_periodic_request_id = 3;
    s_periodic_deadline_us = clock_us + INA_MEASURE_TIMEOUT_US;
    s_next_periodic_us = INT64_MAX;
    clock_us = s_periodic_deadline_us;
    scheduler_locked(clock_us, clock_us);
    REQUIRE(!s_periodic_pending && s_core.ble.state == BLE_FSM_STOPPING);
    e.request_id = 3;
    process_event_locked(&e);
    REQUIRE(s_core.charging_monitor.state == CHARGING_MONITOR_IDLE);
}

static void test_ntc_divider(void) {
    // At 25 C, 10 kOhm in parallel with R29 gives about 479 mV.
    REQUIRE(fabsf(ntc_mv_to_celsius(479) - 25.0f) < 0.2f);
    REQUIRE(ntc_mv_to_celsius(300) > 25.0f);
    REQUIRE(ntc_mv_to_celsius(700) < 25.0f);
    REQUIRE(isnan(ntc_mv_to_celsius(0)));
    REQUIRE(isnan(ntc_mv_to_celsius(1048)));
    REQUIRE(isnan(ntc_mv_to_celsius(NAN)));
}

static void test_sw2(int64_t held_us) {
    testing_sw2 = true;
    failure = NONE;
    locked = true;
    pairing = false;
    trust_resets = config_resets = activations = starts = 0;
    runtime_core_init(&s_core, NULL, NULL, NULL, false, false, 0, false, false, 0);
    REQUIRE(buzzer_fsm_init(&s_core.buzzer, &buzzer_io));
    sw2_down = true;
    pair_button_isr(NULL);
    handle_pair_button_locked(0, 0);
    handle_pair_button_locked(held_us, held_us);
    power_snapshot_t snapshot;
    load_runtime_get_power_snapshot(&snapshot);
    REQUIRE(snapshot.critical_pending && !trust_resets && !config_resets && !starts);
    sw2_down = false;
    handle_pair_button_locked(held_us, held_us);
    handle_pair_button_locked(held_us + 29999, held_us + 29999);
    REQUIRE(!starts && !trust_resets && !config_resets);
    handle_pair_button_locked(held_us + 30000, held_us + 30000);
    handle_pair_button_locked(held_us + 60000, held_us + 60000);
    REQUIRE(starts == 1 && !s_pair_button.active);
    REQUIRE(trust_resets == (held_us >= 5000000));
    REQUIRE(config_resets == (held_us >= 10000000));
    REQUIRE(activations == trust_resets);
    REQUIRE(pairing == (held_us >= 5000000));
    if (pairing) {
        runtime_event_t ready = runtime_event_make(RTEVT_BLE_READY, held_us + 70000);
        ready.operation_id = s_core.ble.operation_id;
        process_event_locked(&ready);
        REQUIRE(s_core.ble.state == BLE_FSM_ADVERTISING);
        uint32_t previous = s_core.ble.adv_request_id;
        pair_button_isr(NULL);
        handle_pair_button_locked(held_us + 80000, held_us + 80000);
        handle_pair_button_locked(held_us + 120000, held_us + 120000);
        REQUIRE(!pairing && activations == 1 && trust_resets == 1);
        REQUIRE(s_core.ble.state == BLE_FSM_ADVERTISING);
        REQUIRE(s_core.ble.adv_request_id != previous);
    }
    testing_sw2 = false;
}

int main(void) {
    test_ntc_divider();
    const struct rlimit no_core = {0, 0};
    if (setrlimit(RLIMIT_CORE, &no_core)) return EXIT_FAILURE;
    unsigned cases = 0;
    for (failure = NONE; failure <= PAIR_TIMER; ++failure) {
        if (failure == OTHER_RESET) {
            for (reset_reason = ESP_RST_UNKNOWN; reset_reason <= ESP_RST_CPU_LOCKUP;
                 ++reset_reason) {
                if (reset_reason == ESP_RST_POWERON || reset_reason == ESP_RST_DEEPSLEEP)
                    continue;
                if (!run_case()) return EXIT_FAILURE;
                ++cases;
            }
        } else {
            if (!run_case()) return EXIT_FAILURE;
            ++cases;
        }
    }
    test_cycle_sleep_policy();
    ++cases;
    test_charge_dispatch();
    test_sw2(100000);
    test_sw2(4999999);
    test_sw2(5000000);
    test_sw2(9999999);
    test_sw2(10000000);
    cases += 5;
    ++cases;
    printf("Boot: %u NDEBUG cases passed\n", cases);
    return EXIT_SUCCESS;
}
