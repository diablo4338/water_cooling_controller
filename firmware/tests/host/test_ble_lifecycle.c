#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ble_fsm.h"
#include "buzzer_fsm.h"
#include "connect_window.h"
#include "load_fsm.h"
#include "power_manager.h"
#include "runtime_core.h"
#include "runtime_events.h"

static int s_failures;

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            printf("  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__,        \
                   #condition);                                             \
            ++s_failures;                                                    \
        }                                                                    \
    } while (0)

typedef struct {
    runtime_core_t core;
    unsigned start_count;
    unsigned stop_count;
    unsigned advertise_count;
    unsigned refresh_count;
    unsigned disconnect_count;
    uint32_t advertising_duration_ms;
} test_runtime_t;

static const load_fsm_config_t k_load_config = {
    .low_current_ma = 100.0f,
    .low_current_timeout_us = 300000000LL,
};

static const buzzer_fsm_config_t k_buzzer_config = {
    .enabled = true,
    .threshold_mv = 7000,
    .low_delay_s = 10,
    .button_ms = 500,
    .low_ms = 1000,
    .combined_ms = 1500,
    .error_on_ms = 150,
    .error_off_ms = 150,
    .error_repeats = 3,
};

static const ble_fsm_config_t k_ble_config = {
    .window_us = CONNECT_WINDOW_US,
};

static void init_runtime(test_runtime_t *runtime) {
    memset(runtime, 0, sizeof(*runtime));
    runtime_core_init(&runtime->core, &k_load_config, &k_buzzer_config,
                      &k_ble_config, false, false, 0, false, false, 0);
}

static runtime_event_t event(runtime_event_kind_t kind, int64_t now_us) {
    return runtime_event_make(kind, now_us);
}

static void step(test_runtime_t *runtime, runtime_event_t event,
                 int64_t now_us) {
    runtime_command_list_t commands;
    runtime_command_list_init(&commands);
    runtime_core_step(&runtime->core, &event, now_us, &commands);
    for (uint8_t i = 0; i < commands.count; ++i) {
        switch (commands.items[i].kind) {
            case RCMD_BLE_START:
                ++runtime->start_count;
                break;
            case RCMD_BLE_START_ADVERTISING:
                ++runtime->advertise_count;
                runtime->advertising_duration_ms =
                    commands.items[i].duration_ms;
                break;
            case RCMD_BLE_REFRESH_ADVERTISING:
                ++runtime->refresh_count;
                runtime->advertising_duration_ms =
                    commands.items[i].duration_ms;
                break;
            case RCMD_BLE_STOP:
                ++runtime->stop_count;
                break;
            case RCMD_BLE_DISCONNECT:
                ++runtime->disconnect_count;
                break;
            default:
                break;
        }
    }
}

static void press(test_runtime_t *runtime, int64_t now_us) {
    step(runtime, event(RTEVT_THERMAL_BUTTON_PRESSED, now_us), now_us);
}

static void sync_host(test_runtime_t *runtime, int64_t now_us) {
    runtime_event_t synced = event(RTEVT_BLE_READY, now_us);
    synced.operation_id = runtime->core.ble.operation_id;
    step(runtime, synced, now_us);
}

static void confirm_stop(test_runtime_t *runtime, int64_t now_us) {
    runtime_event_t stopped = event(RTEVT_BLE_STOPPED, now_us);
    stopped.operation_id = runtime->core.ble.operation_id;
    stopped.request_id = runtime->core.ble.stop_request_id;
    step(runtime, stopped, now_us);
}

static void connect_client(test_runtime_t *runtime, uint16_t handle,
                           int64_t now_us) {
    runtime_event_t connected = event(RTEVT_CLIENT_CONNECTED, now_us);
    connected.operation_id = runtime->core.ble.operation_id;
    connected.request_id = runtime->core.ble.adv_request_id;
    connected.conn_handle = handle;
    step(runtime, connected, now_us);
}

static bool ble_sleep_allowed(const test_runtime_t *runtime,
                              load_fsm_state_t load_state) {
    power_snapshot_t snapshot = {
        .ble_state = runtime->core.ble.state,
        .load_state = load_state,
        .buzzer_state = BUZZER_FSM_IDLE,
    };
    return power_manager_can_sleep(&snapshot);
}

static void test_boot_and_one_shot_start(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 1000000), 1000000);
    CHECK(runtime.core.ble.state == BLE_FSM_OFF);
    CHECK(runtime.start_count == 0);

    press(&runtime, 2000000);
    uint32_t first_operation = runtime.core.ble.operation_id;
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 1);
    press(&runtime, 3000000);
    CHECK(runtime.start_count == 1);
    CHECK(runtime.core.ble.operation_id == first_operation);
    CHECK(runtime.core.ble.window_deadline_us == 63000000LL);
}

static void test_power_on_window(void) {
    test_runtime_t runtime;
    const int64_t start = 1234;
    const int64_t deadline = start + CONNECT_WINDOW_US;
    runtime_event_t boot = event(RTEVT_POWER_ON, 1700000000000000LL);
    init_runtime(&runtime);
    step(&runtime, boot, start);
    CHECK(runtime.core.load.state == LOAD_FSM_STARTING);
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 1 && runtime.advertise_count == 0);
    CHECK(runtime.core.ble.window_deadline_us == deadline);
    runtime_event_t stale = event(RTEVT_BLE_READY, start + 1);
    stale.operation_id = runtime.core.ble.operation_id + 1;
    step(&runtime, stale, start + 1);
    CHECK(runtime.advertise_count == 0);
    sync_host(&runtime, start + 2);
    sync_host(&runtime, start + 3);
    CHECK(runtime.advertise_count == 1 && runtime.refresh_count == 0);
    CHECK(runtime.core.ble.window_deadline_us == deadline);
    CHECK(runtime.core.load.state == LOAD_FSM_STARTING);
    press(&runtime, start + 4);
    CHECK(runtime.core.ble.window_deadline_us == deadline + 4);
    CHECK(runtime.start_count == 1 && runtime.refresh_count == 0);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, deadline + 4), deadline + 4);
    CHECK(runtime.stop_count == 1);

    init_runtime(&runtime);
    step(&runtime, boot, start);
    sync_host(&runtime, deadline);
    CHECK(runtime.stop_count == 1 && runtime.advertise_count == 0);
}

static void test_sync_starts_advertising_and_press_extends_window(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    press(&runtime, 10000000LL);
    CHECK(runtime.start_count == 1);
    sync_host(&runtime, 11000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    CHECK(runtime.advertise_count == 1);
    CHECK(runtime.advertising_duration_ms == INT32_MAX);
    CHECK(runtime.core.ble.window_deadline_us == 70000000LL);

    press(&runtime, 20000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    CHECK(runtime.start_count == 1);
    CHECK(runtime.core.ble.window_deadline_us == 80000000LL);
    CHECK(runtime.refresh_count == 0);
}

static void test_repeated_press_extends_without_restarting_advertising(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    CHECK(runtime.advertise_count == 1);
    CHECK(runtime.advertising_duration_ms == INT32_MAX);
    uint32_t advertising_request = runtime.core.ble.adv_request_id;

    press(&runtime, 20000000LL);
    press(&runtime, 30000000LL);
    CHECK(runtime.core.ble.window_deadline_us == 90000000LL);
    CHECK(runtime.start_count == 1);
    CHECK(runtime.advertise_count == 1);
    CHECK(runtime.refresh_count == 0);
    CHECK(runtime.core.ble.adv_request_id == advertising_request);

    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000LL), 60000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 89999999LL), 89999999LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 90000000LL), 90000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);

    step(&runtime, event(RTEVT_ADV_COMPLETE, 91000000LL), 91000000LL);
    press(&runtime, 92000000LL);
    CHECK(runtime.start_count == 1);
    confirm_stop(&runtime, 93000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 2);
    CHECK(runtime.advertise_count == 1);
    CHECK(runtime.refresh_count == 0);
}

static void test_advertising_deadline_needs_no_complete_callback(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000LL);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 59999999LL), 59999999LL);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000LL), 60000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.disconnect_count == 0);
    CHECK(runtime.stop_count == 1);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_IDLE));
    confirm_stop(&runtime, 61000000LL);
    CHECK(ble_sleep_allowed(&runtime, LOAD_FSM_IDLE));
}

static void test_connected_survives_window_and_stops_on_disconnect(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000);
    connect_client(&runtime, 9, 2000000);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 700000000), 700000000);
    press(&runtime, 701000000);
    CHECK(runtime.core.ble.state == BLE_FSM_CONNECTED);
    CHECK(runtime.start_count == 1);
    CHECK(runtime.stop_count == 0);

    runtime_event_t disconnected = event(RTEVT_CLIENT_DISCONNECTED, 702000000);
    disconnected.operation_id = runtime.core.ble.operation_id;
    disconnected.conn_handle = 9;
    step(&runtime, disconnected, 702000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.stop_count == 1);
    CHECK(runtime.advertise_count == 1);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
    confirm_stop(&runtime, 703000000);
    CHECK(runtime.core.ble.state == BLE_FSM_OFF);
    CHECK(ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
}

static void test_pairing_press_restarts_after_shutdown(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000);
    connect_client(&runtime, 9, 2000000);
    step(&runtime, event(RTEVT_BLE_PAIRING_REQUEST, 3000000), 3000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.stop_count == 1);
    CHECK(runtime.start_count == 1);
    confirm_stop(&runtime, 4000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 2);
    CHECK(runtime.core.ble.window_deadline_us == 64000000);
}

static void test_pair_finish_targets_current_connection(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000);
    connect_client(&runtime, 9, 2000000);
    runtime_event_t finish = event(RTEVT_BLE_PAIR_FINISH_DISCONNECT, 3000000);
    finish.conn_handle = 9;
    step(&runtime, finish, 3000000);
    CHECK(runtime.disconnect_count == 0);
    finish.operation_id = runtime.core.ble.operation_id;
    step(&runtime, finish, 3000001);
    CHECK(runtime.disconnect_count == 1);
    CHECK(runtime.core.ble.state == BLE_FSM_CONNECTED);
}

static void test_post_pair_window(void) {
    test_runtime_t r;
    init_runtime(&r);
    step(&r, event(RTEVT_BLE_PAIRING_REQUEST, 0), 0);
    sync_host(&r, 1000000);
    connect_client(&r, 9, 2000000);
    runtime_event_t e = event(RTEVT_CLIENT_DISCONNECTED, 3000000);
    e.pairing_completed = true;
    e.operation_id = r.core.ble.operation_id;
    e.conn_handle = 10;
    step(&r, e, 3000000);
    CHECK(r.core.ble.state == BLE_FSM_CONNECTED);
    e.conn_handle = 9;
    step(&r, e, 3000000);
    CHECK(r.core.ble.state == BLE_FSM_ADVERTISING);
    CHECK(r.core.ble.window_deadline_us == 63000000);
    CHECK(r.start_count == 1 && r.stop_count == 0);
    step(&r, event(RTEVT_DEADLINE_CHECK, 63000000), 63000000);
    CHECK(r.core.ble.state == BLE_FSM_STOPPING);
}

static void test_host_reset_stops_current_window(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000);
    runtime_event_t reset = event(RTEVT_BLE_HOST_RESET, 2000000);
    step(&runtime, reset, 2000000);
    CHECK(runtime.core.ble.state == BLE_FSM_ADVERTISING);
    reset.operation_id = runtime.core.ble.operation_id;
    step(&runtime, reset, 2000001);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.stop_count == 1);
    confirm_stop(&runtime, 3000000);
    CHECK(runtime.core.ble.state == BLE_FSM_OFF);
}

static void test_stop_failure_and_late_ack(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000), 60000000);
    runtime_event_t result = event(RTEVT_BLE_STOP_FAILED, 61000000);
    result.operation_id = runtime.core.ble.operation_id;
    result.request_id = runtime.core.ble.stop_request_id;
    step(&runtime, result, 61000000);
    CHECK(runtime.core.ble.state == BLE_FSM_ERROR);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));

    press(&runtime, 62000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.stop_count == 2);
    CHECK(runtime.start_count == 1);
    result.kind = RTEVT_BLE_STOPPED;
    step(&runtime, result, 63000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 73000000), 73000000);
    CHECK(runtime.core.ble.state == BLE_FSM_ERROR);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
    confirm_stop(&runtime, 74000000);
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 2);
}
static void test_startup_failure_and_missing_sync_are_bounded(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    step(&runtime, event(RTEVT_POWER_ON, 0), 0);
    press(&runtime, 59000000LL);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000LL), 60000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 119000000LL), 119000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    CHECK(runtime.start_count == 1);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_IDLE));

    init_runtime(&runtime);
    step(&runtime, event(RTEVT_POWER_ON, 0), 0);
    runtime_event_t failed = event(RTEVT_BLE_START_FAILED, 1000000LL);
    failed.operation_id = runtime.core.ble.operation_id;
    step(&runtime, failed, 1000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
}

static void test_stale_and_duplicate_events_cannot_restart_lifecycle(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    press(&runtime, 0);
    sync_host(&runtime, 1000000LL);
    uint32_t operation = runtime.core.ble.operation_id;
    uint32_t request = runtime.core.ble.adv_request_id;
    step(&runtime, event(RTEVT_BLE_READY, 2000000LL), 2000000LL);
    CHECK(runtime.advertise_count == 1);

    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000LL), 60000000LL);
    runtime_event_t stale_sync = event(RTEVT_BLE_READY, 61000000LL);
    stale_sync.operation_id = operation;
    step(&runtime, stale_sync, 61000000LL);
    runtime_event_t stale_connection = event(RTEVT_CLIENT_CONNECTED,
                                             62000000LL);
    stale_connection.operation_id = operation;
    stale_connection.request_id = request;
    stale_connection.conn_handle = 11;
    step(&runtime, stale_connection, 62000000LL);
    runtime_event_t duplicate_disconnect = event(RTEVT_CLIENT_DISCONNECTED,
                                                 63000000LL);
    duplicate_disconnect.conn_handle = 11;
    step(&runtime, duplicate_disconnect, 63000000LL);
    press(&runtime, 64000000LL);
    CHECK(runtime.core.ble.state == BLE_FSM_STOPPING);
    confirm_stop(&runtime, 65000000LL);

    CHECK(runtime.core.ble.state == BLE_FSM_STARTING);
    CHECK(runtime.start_count == 2);
    CHECK(runtime.advertise_count == 1);
    CHECK(runtime.disconnect_count == 0);
}

static void test_power_manager_ble_eligibility_and_working_load(void) {
    test_runtime_t runtime;
    init_runtime(&runtime);
    CHECK(ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
    press(&runtime, 0);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_IDLE));
    sync_host(&runtime, 1000000LL);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_IDLE));
    step(&runtime, event(RTEVT_DEADLINE_CHECK, 60000000LL), 60000000LL);
    CHECK(!ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
    confirm_stop(&runtime, 61000000LL);
    CHECK(ble_sleep_allowed(&runtime, LOAD_FSM_WORKING));
}

static void current(test_runtime_t *r, int seconds, float ma) {
    int64_t now = seconds * 1000000LL;
    runtime_event_t e = event(RTEVT_INA_SAMPLE_OK, now);
    e.context = MEASURE_PERIODIC;
    e.current_ma = ma;
    e.voltage_v = 7.5f;
    step(r, e, now);
}

static void disconnect(test_runtime_t *r, int64_t now) {
    runtime_event_t e = event(RTEVT_CLIENT_DISCONNECTED, now);
    e.operation_id = r->core.ble.operation_id;
    e.conn_handle = r->core.ble.conn_handle;
    step(r, e, now);
}

static void test_charge_window(void) {
    test_runtime_t r;
    init_runtime(&r);
    current(&r, 1, -100);
    CHECK(r.start_count == 0);
    power_snapshot_t snapshot = {.charging_detection_pending = true};
    CHECK(power_manager_sleep_block_reason(&snapshot) == POWER_BLOCK_CHARGING_DETECTION);
    current(&r, 2, -100);
    sync_host(&r, 2100000);
    press(&r, 2200000);
    for (int i = 3; i <= 70; ++i) {
        current(&r, i, -1);
        step(&r, event(RTEVT_DEADLINE_CHECK, 0), i * 1000000LL);
    }
    CHECK(r.start_count == 1 && r.advertise_count == 1 && r.stop_count == 0);
    CHECK(ble_fsm_remaining_ms(&r.core.ble, 70000000) == INT32_MAX);
    connect_client(&r, 2, 70100000);
    disconnect(&r, 70200000);
    CHECK(r.advertise_count == 2 && r.stop_count == 0);
    connect_client(&r, 3, 70300000);
    for (int i = 71; i <= 76; ++i) current(&r, i, 0);
    CHECK(r.core.ble.state == BLE_FSM_CONNECTED);
    CHECK(r.core.ble.window_deadline_us == 136000000);
    disconnect(&r, 80000000);
    CHECK(r.advertise_count == 3);
    step(&r, event(RTEVT_DEADLINE_CHECK, 0), 135999999);
    CHECK(r.stop_count == 0);
    step(&r, event(RTEVT_DEADLINE_CHECK, 0), 136000000);
    CHECK(r.stop_count == 1);
}

static void test_charge_error(void) {
    test_runtime_t r;
    init_runtime(&r);
    current(&r, 1, -1);
    current(&r, 2, -1);
    sync_host(&r, 2100000);
    step(&r, event(RTEVT_INA_SAMPLE_FAILED, 0), 3000000);
    CHECK(r.stop_count == 1);
    current(&r, 4, -1);
    current(&r, 5, -1);
    confirm_stop(&r, 5100000);
    CHECK(r.start_count == 2 && r.core.ble.window_mode == BLE_WINDOW_HELD);
    sync_host(&r, 5200000);
    connect_client(&r, 1, 5300000);
    step(&r, event(RTEVT_INA_SAMPLE_FAILED, 0), 6000000);
    CHECK(r.disconnect_count == 0 && r.core.ble.state == BLE_FSM_CONNECTED);
    disconnect(&r, 6100000);
    CHECK(r.stop_count == 2);
}

static void test_charge_recovery(void) {
    test_runtime_t r;
    init_runtime(&r);
    current(&r, 1, -1);
    current(&r, 2, -1);
    sync_host(&r, 2100000);
    runtime_event_t e = event(RTEVT_ADV_COMPLETE, 0);
    e.operation_id = r.core.ble.operation_id;
    e.request_id = r.core.ble.adv_request_id;
    step(&r, e, 2200000);
    step(&r, e, 2300000);
    CHECK(r.advertise_count == 2 && r.stop_count == 0);
    e.kind = RTEVT_BLE_HOST_RESET;
    step(&r, e, 2400000);
    confirm_stop(&r, 2500000);
    CHECK(r.start_count == 1 && r.core.ble.state == BLE_FSM_OFF);
    for (int i = 3; i <= 8; ++i) {
        current(&r, i, -1);
        step(&r, event(RTEVT_DEADLINE_CHECK, 0), i * 1000000LL);
    }
    CHECK(r.start_count == 2 && r.core.ble.window_mode == BLE_WINDOW_HELD);
    for (int i = 9; i <= 68; ++i) current(&r, i, -1);
    step(&r, event(RTEVT_DEADLINE_CHECK, 0), 68000000);
    CHECK(r.core.ble.state == BLE_FSM_STOPPING);
}

static void test_charge_resume_and_expiry(void) {
    test_runtime_t r;
    init_runtime(&r);
    step(&r, event(RTEVT_BLE_WINDOW_REQUEST, 0), 1);
    sync_host(&r, 2);
    step(&r, event(RTEVT_INA_SAMPLE_FAILED, 0), 3);
    CHECK(r.core.ble.state == BLE_FSM_ADVERTISING);
    current(&r, 1, -1);
    current(&r, 2, -1);
    for (int i = 3; i <= 8; ++i) current(&r, i, 1);
    CHECK(r.core.ble.window_deadline_us == 68000000);
    current(&r, 9, -1);
    current(&r, 10, -1);
    CHECK(r.core.ble.window_mode == BLE_WINDOW_HELD);
    CHECK(r.start_count == 1 && r.advertise_count == 1);
    for (int i = 11; i <= 16; ++i) current(&r, i, 0);
    connect_client(&r, 1, 17000000);
    step(&r, event(RTEVT_DEADLINE_CHECK, 0), 76000000);
    CHECK(r.core.ble.state == BLE_FSM_CONNECTED);
    disconnect(&r, 77000000);
    CHECK(r.stop_count == 1 && r.advertise_count == 1);
}

typedef void (*test_fn_t)(void);

typedef struct {
    const char *name;
    test_fn_t run;
} test_case_t;

int main(void) {
    const test_case_t tests[] = {
        {"charge_window", test_charge_window},
        {"charge_error", test_charge_error},
        {"charge_resume_and_expiry", test_charge_resume_and_expiry},
        {"charge_recovery", test_charge_recovery},
        {"boot_and_one_shot_start", test_boot_and_one_shot_start},
        {"power_on_window", test_power_on_window},
        {"sync_and_advertising_extension",
         test_sync_starts_advertising_and_press_extends_window},
        {"repeated_press_without_advertising_restart",
         test_repeated_press_extends_without_restarting_advertising},
        {"advertising_deadline_without_callback",
         test_advertising_deadline_needs_no_complete_callback},
        {"connected_until_disconnect", test_connected_survives_window_and_stops_on_disconnect},
        {"pairing_press_restarts_after_shutdown", test_pairing_press_restarts_after_shutdown},
        {"post_pair_window", test_post_pair_window},
        {"pair_finish_targets_current_connection", test_pair_finish_targets_current_connection},
        {"host_reset_stops_current_window", test_host_reset_stops_current_window},
        {"stop_failure_and_late_ack", test_stop_failure_and_late_ack},
        {"bounded_startup_failure",
         test_startup_failure_and_missing_sync_are_bounded},
        {"stale_and_duplicate_events",
         test_stale_and_duplicate_events_cannot_restart_lifecycle},
        {"power_manager_eligibility",
         test_power_manager_ble_eligibility_and_working_load},
    };
    const size_t count = sizeof(tests) / sizeof(tests[0]);
    unsigned failed_tests = 0;
    for (size_t i = 0; i < count; ++i) {
        int failures_before = s_failures;
        printf("[ RUN  ] %s\n", tests[i].name);
        tests[i].run();
        if (s_failures == failures_before) {
            printf("[ PASS ] %s\n", tests[i].name);
        } else {
            printf("[ FAIL ] %s\n", tests[i].name);
            ++failed_tests;
        }
    }
    printf("%zu BLE lifecycle tests, %u failed, %d assertion failures\n",
           count, failed_tests, s_failures);
    return failed_tests == 0 ? 0 : 1;
}
