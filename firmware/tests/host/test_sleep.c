#include <assert.h>
#include <setjmp.h>
#include <stdio.h>

/* Exercise real sleep preparation and RTC data with a deterministic clock. */
#include "load_runtime.c"

void run_sleep_attempt(void (*attempt)(void), bool fail, unsigned expected_transfers);

enum scenario {
    NORMAL, BUS_ERROR, EVENT, ABORT, BUTTON, EXPIRED, TIMER_ERROR, HOLD_ERROR,
    AFTER_HOLD, LIGHT_ERROR, STARTUP, SHUTDOWN, PERIODIC, CHARGING, BLE, BEEP, REED
};
static enum scenario test;
static runtime_sleep_type_t mode;
static int64_t now;
static unsigned reads, timers, holds, restores, entries;
static bool gpio_wake;
static jmp_buf deep_wake;

int __wrap_gettimeofday(struct timeval *tv, void *tz) {
    tv->tv_sec = now / 1000000;
    tv->tv_usec = now % 1000000;
    return 0;
}

void runtime_config_get(runtime_config_t *out) {
    *out = (runtime_config_t){.sleep_type = mode, .deep_sleep_ms = 5000};
}

void sleep_config_read(void) {
    assert(!timers && !holds && !entries);
    if (++reads == 1) {
        now += 100000;
        if (test == BUTTON) pair_button_isr(NULL);
    }
}

size_t action_executor_pending(void) { return 0; }
size_t event_bus_pending(void) { return test == EVENT && reads; }
bool event_bus_sleep_abort_requested(void) {
    return (test == ABORT && reads) || (test == AFTER_HOLD && holds);
}
int gpio_get_level(gpio_num_t pin) { return 1; }
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t us) {
    assert(reads == (test == BUS_ERROR ? 1U : 2U));
    assert(us == (s_core.load.state == LOAD_FSM_NEED_CHARGING ? 900000U : 5000000U));
    ++timers;
    return test == TIMER_ERROR ? ESP_FAIL : ESP_OK;
}
esp_err_t load_output_hold(void) {
    assert(timers == 1 && !holds);
    ++holds;
    return test == HOLD_ERROR ? ESP_FAIL : ESP_OK;
}
esp_err_t load_output_restore(bool enabled) {
    assert(holds && enabled == s_core.load.output_on);
    ++restores;
    return ESP_OK;
}
esp_err_t gpio_wakeup_enable(gpio_num_t pin, int type) {
    assert(pin == PAIR_BUTTON_GPIO && type == GPIO_INTR_LOW_LEVEL && holds);
    return ESP_OK;
}
esp_err_t esp_sleep_enable_gpio_wakeup(void) { gpio_wake = true; return ESP_OK; }
esp_err_t esp_sleep_disable_wakeup_source(int source) {
    assert(source == ESP_SLEEP_WAKEUP_GPIO);
    gpio_wake = false;
    return ESP_OK;
}
esp_err_t esp_light_sleep_start(void) {
    assert(mode == SLEEP_TYPE_LIGHT && holds && gpio_wake && timers == 2);
    ++entries;
    return test == LIGHT_ERROR ? ESP_FAIL : ESP_OK;
}
void esp_deep_sleep_start(void) {
    assert(mode == SLEEP_TYPE_DEEP && holds && !gpio_wake && timers == 1);
    ++entries;
    longjmp(deep_wake, 1);
}

static void attempt(void) {
    if (setjmp(deep_wake) == 0) {
        bool woke = load_runtime_prepare_sleep();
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
    run_sleep_attempt(attempt, test == BUS_ERROR, test >= STARTUP ? 0 : test == BUS_ERROR ? 1 : 3);
}

void test_runtime_sleep(void) {
    for (mode = SLEEP_TYPE_DEEP; mode <= SLEEP_TYPE_LIGHT; ++mode) {
        run(NORMAL, LOAD_FSM_NEED_CHARGING, false);
        run(NORMAL, LOAD_FSM_NEED_CHARGING, true);
        run(NORMAL, LOAD_FSM_WORKING, false);
        for (enum scenario i = NORMAL; i <= REED; ++i) {
            if (i == LIGHT_ERROR && mode != SLEEP_TYPE_LIGHT) continue;
            run(i, i == EXPIRED || i == CHARGING ? LOAD_FSM_NEED_CHARGING : LOAD_FSM_IDLE, false);
        }
    }
    puts("Sleep preparation, cancellation and next INA226 sample passed");
}
