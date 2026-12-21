#include <assert.h>
#include <setjmp.h>
#include <stdio.h>

/* Exercise real sleep preparation and RTC data with a deterministic clock. */
#include "load_runtime.c"

void run_sleep_attempt(void (*attempt)(void), bool fail, unsigned expected_transfers);

enum scenario {
    NORMAL, BUS_ERROR, EVENT, ABORT, BUTTON, EXPIRED, TIMER_ERROR, HOLD_ERROR,
    AUX_ERROR, AFTER_HOLD, LIGHT_ERROR, STARTUP, SHUTDOWN, PERIODIC, CHARGING, BLE, BEEP, WORKING_POLICY, REED
};
static enum scenario test;
static runtime_sleep_type_t mode;
static int64_t now;
static unsigned reads, timers, holds, restores, entries;
static bool gpio_wake, masked, low, held;
enum fault { OK, MASK, PIN, SOURCE, DISABLE_SOURCE, DISABLE_PIN, EDGE, ENABLE,
             TIMER2, PRESS_BEFORE, SHORT_PRESS, LONG_PRESS, DEEP_RETURN };
static enum fault fault;
static unsigned restore_errors;
static bool extended;
static bool expected_on;
static load_fsm_state_t expected_state;
static jmp_buf deep_wake;

int __wrap_gettimeofday(struct timeval *tv, void *tz) {
    tv->tv_sec = now / 1000000;
    tv->tv_usec = now % 1000000;
    return 0;
}

void runtime_config_get(runtime_config_t *out) {
    *out = (runtime_config_t){.sleep_type = mode, .sleep_ms = 14400000,
        .prevent_sleep_while_working = test == WORKING_POLICY};
}

void sleep_config_read(void) {
    assert(!timers && !holds && !entries);
    if (++reads == 1) {
        now += 100000;
        if (test == BUTTON) pair_button_isr(NULL);
    }
}

bool event_bus_delivery_faulted(void) { return false; }
size_t action_executor_pending(void) { return 0; }
size_t event_bus_pending(void) { return test == EVENT && reads; }
bool event_bus_sleep_abort_requested(void) {
    return (test == ABORT && reads) || (test == AFTER_HOLD && holds);
}
int gpio_get_level(gpio_num_t pin) { return !held; }
esp_err_t gpio_intr_disable(gpio_num_t pin) {
    assert(pin == PAIR_BUTTON_GPIO);
    if (fault == MASK) return ESP_FAIL;
    masked = true;
    return ESP_OK;
}
esp_err_t gpio_intr_enable(gpio_num_t pin) {
    assert(pin == PAIR_BUTTON_GPIO && !low);
    if (fault == ENABLE) return ESP_FAIL;
    masked = false;
    return ESP_OK;
}
esp_err_t gpio_set_intr_type(gpio_num_t pin, int type) {
    assert(masked && pin == PAIR_BUTTON_GPIO && type == GPIO_INTR_NEGEDGE);
    if (fault == EDGE) return ESP_FAIL;
    low = false;
    return ESP_OK;
}
esp_err_t gpio_wakeup_disable(gpio_num_t pin) {
    assert(masked && pin == PAIR_BUTTON_GPIO);
    return fault == DISABLE_PIN ? ESP_FAIL : ESP_OK;
}
int esp_sleep_get_wakeup_cause(void) {
    return fault == SHORT_PRESS || fault == LONG_PRESS ? ESP_SLEEP_WAKEUP_GPIO : 0;
}
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t us) {
    assert(reads == (test == BUS_ERROR ? 1U : 2U));
    assert(us == (s_core.load.state == LOAD_FSM_NEED_CHARGING ? 900000U : 14400000000ULL));
    ++timers;
    if (timers == 2 && fault == TIMER2) return ESP_FAIL;
    if (timers == 2 && fault == PRESS_BEFORE) held = true;
    return test == TIMER_ERROR ? ESP_FAIL : ESP_OK;
}
static unsigned aux_held, idle_levels;
#define AUX_MASK ((1U << 2) | (1U << 7) | (1U << 8))
esp_err_t gpio_set_level(gpio_num_t pin, int level) {
    assert(holds && !aux_held && level == (pin == 2));
    idle_levels |= 1U << pin;
    return ESP_OK;
}
esp_err_t gpio_hold_en(gpio_num_t pin) {
    assert(idle_levels == (AUX_MASK & ~(1U << 8)));
    assert(AUX_MASK & (1U << pin));
    if (test == AUX_ERROR && pin == 2) return ESP_FAIL;
    aux_held |= 1U << pin;
    return ESP_OK;
}
esp_err_t gpio_hold_dis(gpio_num_t pin) {
    assert(AUX_MASK & (1U << pin));
    aux_held &= ~(1U << pin);
    return ESP_OK;
}
esp_err_t load_output_hold(void) {
    assert(timers == 1 && !holds);
    ++holds;
    return test == HOLD_ERROR ? ESP_FAIL : ESP_OK;
}
esp_err_t load_output_restore(bool enabled) {
    assert(holds && enabled == (restores ? true : s_core.load.output_on));
    if (++restores <= restore_errors) return ESP_FAIL;
    return ESP_OK;
}
esp_err_t gpio_wakeup_enable(gpio_num_t pin, int type) {
    assert(pin == PAIR_BUTTON_GPIO && type == GPIO_INTR_LOW_LEVEL && holds && masked && !low);
    low = true;
    if (fault == PIN) return ESP_FAIL;
    return ESP_OK;
}
esp_err_t esp_sleep_enable_gpio_wakeup(void) { gpio_wake = true; return fault == SOURCE ? ESP_FAIL : ESP_OK; }
esp_err_t esp_sleep_disable_wakeup_source(int source) {
    assert(source == ESP_SLEEP_WAKEUP_GPIO);
    if (fault == DISABLE_SOURCE) return ESP_FAIL;
    gpio_wake = false;
    return ESP_OK;
}
esp_err_t esp_light_sleep_start(void) {
    assert(aux_held == AUX_MASK);
    assert(mode == SLEEP_TYPE_LIGHT && holds && gpio_wake && timers == 2);
    ++entries;
    assert(masked && low);
    if (fault == LONG_PRESS) held = true;
    return test == LIGHT_ERROR ? ESP_FAIL : ESP_OK;
}
void esp_deep_sleep_start(void) {
    assert(aux_held == AUX_MASK);
    assert(mode == SLEEP_TYPE_DEEP && holds && !gpio_wake && timers == 1);
    ++entries;
    if (fault != DEEP_RETURN) longjmp(deep_wake, 1);
}

static void attempt(void) {
    if (setjmp(deep_wake) == 0) {
        bool woke = load_runtime_prepare_sleep();
        assert(!aux_held);
        if (extended) {
            assert(woke == (!restore_errors && (fault == SHORT_PRESS || fault == LONG_PRESS)));
            assert(restores == (restore_errors ? 2U : 1U));
            assert(s_core.load.state == (restore_errors == 2 ? LOAD_FSM_ERROR :
                                         restore_errors ? LOAD_FSM_WORKING : expected_state));
            if (!restore_errors) assert(s_core.load.output_on == expected_on);
            assert(take_pair_button_press() ==
                   (fault == PRESS_BEFORE || fault == SHORT_PRESS || fault == LONG_PRESS));
            assert(!take_pair_button_press());
            if (fault == PRESS_BEFORE) assert(!entries);
            if (fault == EDGE) assert(masked);
            return;
        }
        assert(woke == (mode == SLEEP_TYPE_LIGHT && test <= BUS_ERROR));
    }
    assert(entries == (test <= BUS_ERROR || test == LIGHT_ERROR));
    assert(!gpio_wake && restores == (holds && !(entries && mode == SLEEP_TYPE_DEEP)));
    if (test >= EVENT && test <= EXPIRED) assert(!timers);
    if (test == AFTER_HOLD || test == HOLD_ERROR) assert(holds);
    if (entries) {
        assert(s_retained.charging == (s_core.load.state == LOAD_FSM_NEED_CHARGING));
        if (s_retained.charging) {
            assert(s_retained.charging_output_on == s_core.load.output_on);
            assert(s_retained.charging_phase_us == s_core.load.charging_deadline_us);
        } else {
            assert((s_retained.load.mode == LOAD_WORKING) == s_core.load.output_on);
        }
    }
}

static void noop(void) {}
static const buzzer_io_t io = {.lock = noop, .unlock = noop};

static void run(enum scenario scenario, load_fsm_state_t state, bool phase_on) {
    test = scenario;
    aux_held = idle_levels = 0;
    reads = timers = holds = restores = entries = 0;
    now = 1000000;
    s_core = (runtime_core_t){0};
    s_core.buzzer.io = &io;
    s_pair_button_irq_pending = false;
    s_next_periodic_us = now + 3000000;
    if (state == LOAD_FSM_NEED_CHARGING) {
        load_fsm_restore_charging(&s_core.load, phase_on,
                                  now + (test == EXPIRED ? 100000 : 1000000),
                                  now + 4000000);
    } else {
        load_fsm_init(&s_core.load, state == LOAD_FSM_WORKING, false, 0);
    }
    s_core.startup.request_id = test == STARTUP;
    s_core.shutdown.request_id = test == SHUTDOWN;
    s_periodic_pending = test == PERIODIC;
    s_core.load.charging_measure_pending = test == CHARGING;
    s_reed_detector.active = test == REED;
    if (test == BLE) s_core.ble.state = BLE_FSM_STARTING;
    if (test == BEEP) s_core.buzzer.state = BUZZER_FSM_BEEPING;
    expected_state = state;
    expected_on = s_core.load.output_on;
    run_sleep_attempt(attempt, test == BUS_ERROR, test >= STARTUP ? 0 : test == BUS_ERROR ? 1 : 3);
}

void test_runtime_sleep(void) {
    for (mode = SLEEP_TYPE_DEEP; mode <= SLEEP_TYPE_LIGHT; ++mode) {
        run(NORMAL, LOAD_FSM_NEED_CHARGING, false);
        run(NORMAL, LOAD_FSM_NEED_CHARGING, true);
        run(NORMAL, LOAD_FSM_WORKING, false);
        for (enum scenario i = NORMAL; i <= REED; ++i) {
            if (i == LIGHT_ERROR && mode != SLEEP_TYPE_LIGHT) continue;
            run(i, i == WORKING_POLICY ? LOAD_FSM_WORKING : i == EXPIRED || i == CHARGING ? LOAD_FSM_NEED_CHARGING : LOAD_FSM_IDLE, false);
        }
    }
    mode = SLEEP_TYPE_LIGHT;
    for (int i = 0; i < 4; ++i) {
        load_fsm_state_t state = i == 0 ? LOAD_FSM_IDLE :
                                 i == 1 ? LOAD_FSM_WORKING : LOAD_FSM_NEED_CHARGING;
        for (int f = MASK; f <= LONG_PRESS; ++f) {
            fault = f;
            extended = true;
            run(NORMAL, state, i == 3);
            runtime_command_list_t commands = {0};
            runtime_event_t event = runtime_event_make(
                state == LOAD_FSM_IDLE ? RTEVT_THERMAL_BUTTON_PRESSED :
                state == LOAD_FSM_WORKING ? RTEVT_INA_SAMPLE_OK : RTEVT_DEADLINE_CHECK, now);
            event.context = MEASURE_PERIODIC;
            event.voltage_v = 12;
            load_fsm_config_t config = {.low_current_ma = 100, .low_current_timeout_us = 1};
            load_fsm_step(&s_core.load, &event, &config, now + 1000000, &commands);
            if (state == LOAD_FSM_IDLE) assert(s_core.load.state == LOAD_FSM_STARTING);
            if (state == LOAD_FSM_WORKING) {
                assert(s_core.load.low_current_pending);
                s_core.load.wheel_stopped = true;
                event.timestamp_us++;
                load_fsm_step(&s_core.load, &event, &config, now + 1000001, &commands);
                assert(s_core.load.state == LOAD_FSM_STOPPING);
            }
            if (state == LOAD_FSM_NEED_CHARGING) {
                assert(s_core.load.charging_phase == (i == 3 ? LOAD_CHARGE_MEASURING :
                                                               LOAD_CHARGE_TURNING_ON));
                if (i == 2) {
                    event.kind = RTEVT_LOAD_GPIO_APPLIED;
                    event.operation_id = s_core.load.operation_id;
                    event.bool_value = true;
                    load_fsm_step(&s_core.load, &event, &config, now + 1000001, &commands);
                }
                event.kind = RTEVT_DEADLINE_CHECK;
                load_fsm_step(&s_core.load, &event, &config, now + 5000000, &commands);
                assert(s_core.load.state == LOAD_FSM_STOPPING);
            }
            fault = OK;
            held = extended = false;
            run(NORMAL, state, i == 3);
            assert(!masked && !low && !gpio_wake);
            pair_button_isr(NULL);
            assert(take_pair_button_press() && !take_pair_button_press());
        }
        extended = true;
        for (restore_errors = 1; restore_errors <= 2; ++restore_errors) {
            run(NORMAL, state, i == 3);
            run(HOLD_ERROR, state, i == 3);
            run(AUX_ERROR, state, i == 3);
            run(AFTER_HOLD, state, i == 3);
            run(LIGHT_ERROR, state, i == 3);
            fault = TIMER2;
            run(NORMAL, state, i == 3);
            fault = SOURCE;
            run(NORMAL, state, i == 3);
            mode = SLEEP_TYPE_DEEP;
            fault = DEEP_RETURN;
            run(NORMAL, state, i == 3);
            mode = SLEEP_TYPE_LIGHT;
            fault = OK;
        }
        restore_errors = 0;
    }
    puts("Sleep preparation, cancellation and next INA226 sample passed");
}
