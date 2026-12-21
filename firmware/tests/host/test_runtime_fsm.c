#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ble_fsm.h"
#include "buzzer_fsm.h"
#include "connect_window.h"
#include "load_fsm.h"
#include "load_state.h"
#include "load_runtime.h"
#include "power_manager.h"
#include "runtime_commands.h"
#include "runtime_core.h"
#include "runtime_events.h"

static int s_failures;
static const char *s_current_test = "";

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++s_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_INT(actual, expected)                                          \
    do {                                                                     \
        long _actual = (long)(actual);                                       \
        long _expected = (long)(expected);                                   \
        if (_actual != _expected) {                                          \
            printf("  CHECK FAILED %s:%d: %s=%ld expected %ld\n",            \
                   __FILE__, __LINE__, #actual, _actual, _expected);         \
            ++s_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_NEAR(actual, expected, tolerance)                              \
    do {                                                                     \
        double _actual = (double)(actual);                                   \
        double _expected = (double)(expected);                               \
        if (fabs(_actual - _expected) > (double)(tolerance)) {               \
            printf("  CHECK FAILED %s:%d: %s=%.6f expected %.6f\n",          \
                   __FILE__, __LINE__, #actual, _actual, _expected);         \
            ++s_failures;                                                    \
        }                                                                    \
    } while (0)

typedef struct {
    uint32_t request_id;
    uint32_t operation_id;
    measure_context_t context;
} ina_record_t;

typedef struct {
    runtime_command_t items[512];
    size_t count;

    int load_on_count;
    int load_off_count;
    uint32_t last_load_on_op;
    uint32_t last_load_off_op;
    size_t last_load_off_index;

    int ina_count;
    ina_record_t ina[64];

    int ble_start_count;
    int ble_stop_count;
    int ble_adv_start_count;
    int ble_adv_refresh_count;
    int ble_disconnect_count;
    uint32_t last_ble_start_op;
    uint32_t last_ble_stop_op;
    uint32_t last_adv_request_id;
    uint32_t last_adv_duration_ms;
} mock_t;

static const load_fsm_config_t k_load_config = {
    .low_current_ma = 100.0f,
    .low_voltage_v = 6.6f,
    .low_current_timeout_us = 300000000LL,
    .need_charging_confirm_us = 5000000LL,
    .measure_timeout_us = 1500000LL,
    .charging_blink_interval_ms = 5000U,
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
    .window_us = 60000000LL,
};

static runtime_event_t make_event(runtime_event_kind_t kind, int64_t now_us) {
    return runtime_event_make(kind, now_us);
}

static runtime_event_t load_ack_event(bool on, uint32_t operation_id,
                                      int64_t now_us) {
    runtime_event_t event = make_event(
        on ? RTEVT_LOAD_GPIO_APPLIED : RTEVT_LOAD_GPIO_APPLIED, now_us);
    event.operation_id = operation_id;
    event.bool_value = on;
    return event;
}

static runtime_event_t load_failed_event(bool on, uint32_t operation_id,
                                         int64_t now_us) {
    runtime_event_t event = make_event(RTEVT_LOAD_GPIO_FAILED, now_us);
    event.operation_id = operation_id;
    event.bool_value = on;
    return event;
}

static runtime_event_t load_verified_event(bool requested_on, bool matches,
                                            uint32_t operation_id,
                                            int32_t error, int64_t now_us) {
    runtime_event_t event = make_event(RTEVT_LOAD_GPIO_VERIFIED, now_us);
    event.operation_id = operation_id;
    event.command_kind = requested_on ? RCMD_LOAD_OUTPUT_ON
                                      : RCMD_LOAD_OUTPUT_OFF;
    event.bool_value = matches;
    event.error = error;
    return event;
}

static size_t count_command(const mock_t *mock, runtime_command_kind_t kind,
                            uint32_t operation_id) {
    size_t count = 0;
    for (size_t i = 0; i < mock->count; ++i) {
        if (mock->items[i].kind == kind &&
            mock->items[i].operation_id == operation_id) ++count;
    }
    return count;
}

static runtime_event_t ina_event(bool ok, uint32_t request_id,
                                 uint32_t operation_id,
                                 measure_context_t context,
                                 float voltage_v, float current_ma,
                                 int64_t now_us) {
    runtime_event_t event = make_event(
        ok ? RTEVT_INA_SAMPLE_OK : RTEVT_INA_SAMPLE_FAILED, now_us);
    event.request_id = request_id;
    event.operation_id = operation_id;
    event.context = context;
    event.voltage_v = voltage_v;
    event.current_ma = current_ma;
    return event;
}

static runtime_event_t action_failed_event(runtime_command_kind_t command_kind,
                                           uint32_t operation_id,
                                           uint32_t request_id,
                                           measure_context_t context,
                                           int32_t error,
                                           int64_t now_us) {
    runtime_event_t event = make_event(RTEVT_ACTION_FAILED, now_us);
    event.command_kind = command_kind;
    event.operation_id = operation_id;
    event.request_id = request_id;
    event.context = context;
    event.error = error;
    return event;
}

static runtime_event_t thermal_press_event(float voltage_v, int64_t now_us) {
    runtime_event_t event =
        make_event(RTEVT_THERMAL_BUTTON_PRESSED, now_us);
    event.voltage_v = voltage_v;
    return event;
}

static int64_t fake_time;
static bool armed;
static bool high;
static void noop(void) {}
static int64_t clock_us(void) { return fake_time; }
static bool set_level(bool level) { high = level; return true; }
static bool arm(uint64_t us) { armed = true; return true; }
static bool stop(void) { armed = false; return true; }
static bool active(void) { return armed; }
static const buzzer_io_t io = {
    .lock = noop, .unlock = noop, .now = clock_us, .level = set_level,
    .arm = arm, .stop = stop, .armed = active,
};

static void init_player(runtime_core_t *core) {
    fake_time = -1;
    armed = false;
    CHECK(buzzer_fsm_init(&core->buzzer, &io));
}

static void finish_phase(runtime_core_t *core) {
    fake_time = core->buzzer.phase_deadline_us;
    armed = false;
    buzzer_timer_elapsed(&core->buzzer);
}

static void init_core(runtime_core_t *core, bool restored_working,
                      bool buzzer_enabled) {
    buzzer_fsm_config_t buzzer_config = k_buzzer_config;
    buzzer_config.enabled = buzzer_enabled;
    runtime_event_reset_ids(1);
    runtime_core_init(core, &k_load_config, &buzzer_config, &k_ble_config,
                      restored_working, false, 0, false, false, 0);
    init_player(core);
    /* Existing GPIO/buzzer scenarios model a stationary wheel. */
    core->load.wheel_stopped = true;
}

static void mock_record(mock_t *mock, const runtime_command_t *command) {
    if (mock->count < sizeof(mock->items) / sizeof(mock->items[0])) {
        mock->items[mock->count++] = *command;
    }

    switch (command->kind) {
        case RCMD_LOAD_OUTPUT_ON:
            ++mock->load_on_count;
            mock->last_load_on_op = command->operation_id;
            break;
        case RCMD_LOAD_OUTPUT_OFF:
            ++mock->load_off_count;
            mock->last_load_off_op = command->operation_id;
            mock->last_load_off_index = mock->count - 1;
            break;
        case RCMD_INA_REQUEST:
            if (mock->ina_count <
                (int)(sizeof(mock->ina) / sizeof(mock->ina[0]))) {
                mock->ina[mock->ina_count++] = (ina_record_t) {
                    .request_id = command->request_id,
                    .operation_id = command->operation_id,
                    .context = command->context,
                };
            }
            break;
        case RCMD_BLE_START:
            ++mock->ble_start_count;
            mock->last_ble_start_op = command->operation_id;
            break;
        case RCMD_BLE_START_ADVERTISING:
            ++mock->ble_adv_start_count;
            mock->last_adv_request_id = command->request_id;
            mock->last_adv_duration_ms = command->duration_ms;
            break;
        case RCMD_BLE_REFRESH_ADVERTISING:
            ++mock->ble_adv_refresh_count;
            mock->last_adv_request_id = command->request_id;
            mock->last_adv_duration_ms = command->duration_ms;
            break;
        case RCMD_BLE_STOP:
            ++mock->ble_stop_count;
            break;
        case RCMD_BLE_DISCONNECT:
            ++mock->ble_disconnect_count;
            break;
        default:
            break;
    }
}

static void step(runtime_core_t *core, mock_t *mock,
                 runtime_event_t event, int64_t now_us) {
    fake_time = now_us;
    event.timestamp_us = now_us;
    runtime_command_list_t commands;
    runtime_command_list_init(&commands);
    runtime_core_step(core, &event, now_us, &commands);
    for (unsigned i = 0; i < commands.count; ++i) mock_record(mock, &commands.items[i]);
}

static void ble_ready(runtime_core_t *core, mock_t *mock, int64_t now_us);
static void test_periodic_failures_silent(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, true, true);

    for (int i = 0; i < 100; ++i) {
        step(&core, &mock,
             ina_event(false, 2000 + (uint32_t)i, 0, MEASURE_PERIODIC,
                       NAN, NAN, (int64_t)i * 1000000LL),
             (int64_t)i * 1000000LL);
    }
    CHECK_INT(core.buzzer.operation_id, 0);
    CHECK(!core.warning.low_pending);
    CHECK(!core.load.low_current_pending);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
}

static void test_independent_faults_preserve_load(void) {
    for (int i = 0; i < 4; ++i) {
        runtime_core_t core;
        mock_t mock = {0};
        init_core(&core, i == 1, true);
        if (i >= 2) load_fsm_restore_charging(&core.load, i == 3, 5000, 10000);
        load_fsm_t before = core.load;
        core.buzzer.state = BUZZER_FSM_FAULT;
        core.ble.state = BLE_FSM_STARTING;
        core.ble.operation_id = 42;
        step(&core, &mock, action_failed_event(RCMD_BLE_START, 42, 0,
                                               MEASURE_PERIODIC, -1, 100), 100);
        step(&core, &mock, ina_event(false, 1, 0, MEASURE_PERIODIC, NAN, NAN, 200), 200);
        step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 300), 300);
        CHECK_INT(core.load.state, before.state);
        CHECK_INT(core.load.output_on, before.output_on);
        CHECK_INT(core.load.charging_phase, before.charging_phase);
        CHECK(!mock.load_on_count && !mock.load_off_count);
        for (size_t j = 0; j < mock.count; ++j) {
            CHECK(mock.items[j].kind != RCMD_LOAD_OUTPUT_RESTORE_ON);
        }
    }
}

static void test_load_gpio_failure_handling(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_POWER_ON, 0), 0);
    uint32_t start_op = mock.last_load_on_op;
    step(&core, &mock, load_failed_event(true, start_op, 100), 100);
    CHECK_INT(mock.ble_start_count, 1);
    CHECK_INT(core.load.state, LOAD_FSM_STARTING);
    CHECK_INT(mock.load_on_count, 2);
    CHECK(!core.load.output_on);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    CHECK_INT(mock.ina_count, 0);

    runtime_core_t second;
    mock_t second_mock;
    memset(&second_mock, 0, sizeof(second_mock));
    init_core(&second, true, true);
    step(&second, &second_mock,
         ina_event(true, 5001, 0, MEASURE_PERIODIC, 12.0f, 50.0f, 0), 0);
    step(&second, &second_mock,
         ina_event(true, 5002, 0, MEASURE_PERIODIC, 12.0f, 50.0f,
                   300000000LL), 300000000LL);
    CHECK_INT(second.load.state, LOAD_FSM_STOPPING);
    uint32_t shutdown_op = second.load.operation_id;
    uint32_t shutdown_req = second_mock.ina[second_mock.ina_count - 1].request_id;
    step(&second, &second_mock,
         ina_event(true, shutdown_req, shutdown_op, MEASURE_SHUTDOWN,
                   12.0f, 50.0f, 301000000LL), 301000000LL);
    CHECK_INT(second_mock.load_off_count, 1);
    uint32_t off_op = second_mock.last_load_off_op;

    step(&second, &second_mock, load_failed_event(false, off_op,
                                                  302000000LL),
         302000000LL);
    CHECK_INT(second.load.state, LOAD_FSM_ERROR);
    CHECK_INT(second_mock.load_off_count, 1);
    uint32_t first = second.load.operation_id;
    CHECK_INT(count_command(&second_mock, RCMD_LOAD_OUTPUT_RESTORE_ON, first), 1);
    step(&second, &second_mock, load_failed_event(true, first, 302000001), 302000001);
    step(&second, &second_mock, make_event(RTEVT_DEADLINE_CHECK, 303000000), 303000000);
    CHECK(!second.load.operation_id);
    step(&second, &second_mock, make_event(RTEVT_DEADLINE_CHECK, 303000001), 303000001);
    uint32_t retry = second.load.operation_id;
    CHECK_INT(count_command(&second_mock, RCMD_LOAD_OUTPUT_RESTORE_ON, retry), 1);
    step(&second, &second_mock, load_ack_event(true, first, 303000002), 303000002);
    CHECK_INT(second.load.state, LOAD_FSM_ERROR);
    step(&second, &second_mock, load_ack_event(true, retry, 303000003), 303000003);
    CHECK_INT(second.load.state, LOAD_FSM_WORKING);
    step(&second, &second_mock,
         ina_event(true, 5003, 0, MEASURE_PERIODIC, 12, 50, 1), 1);
    CHECK(!second.load.low_current_pending);
    step(&second, &second_mock,
         ina_event(true, 5004, 0, MEASURE_PERIODIC, 12, 50, 303000005), 303000005);
    CHECK(second.load.low_current_pending);
    step(&second, &second_mock,
         ina_event(true, 5005, 0, MEASURE_PERIODIC, 12, 50, 603000005), 603000005);
    CHECK_INT(second.load.state, LOAD_FSM_STOPPING);
}

static void test_invalid_current_resets_low_timer(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, true, true);

    step(&core, &mock, ina_event(true, 3001, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 0), 0);
    step(&core, &mock, ina_event(false, 3002, 0, MEASURE_PERIODIC,
                                 NAN, NAN, 100000000LL), 100000000LL);
    step(&core, &mock, ina_event(true, 3003, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 200000000LL), 200000000LL);
    step(&core, &mock, ina_event(true, 3004, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 499000000LL), 499000000LL);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    step(&core, &mock, ina_event(true, 3005, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 500000000LL), 500000000LL);
    CHECK_INT(core.load.state, LOAD_FSM_STOPPING);
    CHECK_INT(mock.load_off_count, 1);
}

static void confirm_ble_stop(runtime_core_t *core, mock_t *mock, int64_t now_us) {
    runtime_event_t stopped = make_event(RTEVT_BLE_STOPPED, now_us);
    stopped.operation_id = core->ble.operation_id;
    stopped.request_id = core->ble.stop_request_id;
    step(core, mock, stopped, now_us);
}

static void test_ble_lazy_start_and_deadline(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000000), 1000000);
    CHECK_INT(mock.ble_start_count, 0);
    CHECK_INT(mock.ble_adv_start_count, 0);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 2000000),
         2000000);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    CHECK_INT(mock.ble_start_count, 1);
    uint32_t op = core.ble.operation_id;

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 12000000),
         12000000);
    CHECK_INT(mock.ble_start_count, 1);
    CHECK_INT(core.ble.window_deadline_us, 72000000LL);

    ble_ready(&core, &mock, 13000000);
    (void)op;
    CHECK_INT(core.ble.state, BLE_FSM_ADVERTISING);
    CHECK_INT(mock.ble_adv_start_count, 1);
    CHECK_INT(mock.last_adv_duration_ms,
              RUNTIME_BLE_ADVERTISING_FOREVER_MS);

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 71000000), 71000000);
    CHECK_INT(core.ble.state, BLE_FSM_ADVERTISING);

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 72000000), 72000000);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    CHECK_INT(mock.ble_stop_count, 1);
    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 73000000),
         73000000);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    confirm_ble_stop(&core, &mock, 74000000);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    CHECK_INT(mock.ble_start_count, 2);
    CHECK_INT(mock.ble_adv_start_count, 1);
}

static void ble_ready(runtime_core_t *core, mock_t *mock, int64_t now_us) {
    runtime_event_t event = make_event(RTEVT_BLE_READY, now_us);
    event.operation_id = core->ble.operation_id;
    step(core, mock, event, now_us);
}

static void connect_current_advertisement(runtime_core_t *core, mock_t *mock,
                                          uint16_t handle, int64_t now_us) {
    runtime_event_t event = make_event(RTEVT_CLIENT_CONNECTED, now_us);
    event.operation_id = core->ble.operation_id;
    event.request_id = core->ble.adv_request_id;
    event.conn_handle = handle;
    step(core, mock, event, now_us);
}

static void test_ble_disconnect_completes_lifecycle(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000000);
    CHECK_INT(core.ble.state, BLE_FSM_ADVERTISING);
    connect_current_advertisement(&core, &mock, 7, 2000000);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);
    CHECK_INT(core.ble.conn_handle, 7);

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 120000000LL),
         120000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);

    runtime_event_t wrong = make_event(RTEVT_CLIENT_DISCONNECTED, 121000000LL);
    wrong.conn_handle = 8;
    step(&core, &mock, wrong, 121000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);

    runtime_event_t disconnect = make_event(RTEVT_CLIENT_DISCONNECTED,
                                            122000000LL);
    disconnect.operation_id = core.ble.operation_id;
    disconnect.conn_handle = 7;
    step(&core, &mock, disconnect, 122000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    CHECK_INT(mock.ble_stop_count, 1);
    CHECK_INT(mock.ble_adv_start_count, 1);
}

static void test_ble_ready_reopens_on_press(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000000);
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 60000000LL),
         60000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 61000000LL),
         61000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    confirm_ble_stop(&core, &mock, 62000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    CHECK_INT(mock.ble_start_count, 2);
    CHECK_INT(mock.ble_stop_count, 1);
}

static void test_ble_adv_complete_stops_host(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000000);
    runtime_event_t complete = make_event(RTEVT_ADV_COMPLETE, 5000000);
    complete.operation_id = core.ble.operation_id;
    complete.request_id = core.ble.adv_request_id;
    step(&core, &mock, complete, 5000000);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    CHECK_INT(mock.ble_stop_count, 1);
    step(&core, &mock, complete, 5100000);
    CHECK_INT(mock.ble_stop_count, 1);
    confirm_ble_stop(&core, &mock, 6000000);
    CHECK_INT(core.ble.state, BLE_FSM_OFF);
    CHECK_INT(mock.ble_adv_start_count, 1);
}

static void test_ble_late_callbacks_ignored(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000000);
    uint32_t old_adv = core.ble.adv_request_id;
    uint32_t old_op = core.ble.operation_id;
    connect_current_advertisement(&core, &mock, 9, 2000000);
    runtime_event_t disconnect = make_event(RTEVT_CLIENT_DISCONNECTED,
                                            63000000LL);
    disconnect.operation_id = old_op;
    disconnect.conn_handle = 9;
    step(&core, &mock, disconnect, 63000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 65000000LL),
         65000000LL);
    confirm_ble_stop(&core, &mock, 66000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);

    runtime_event_t late_complete = make_event(RTEVT_ADV_COMPLETE, 67000000LL);
    late_complete.operation_id = old_op;
    late_complete.request_id = old_adv;
    step(&core, &mock, late_complete, 67000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);

    runtime_event_t late_disconnect = make_event(RTEVT_CLIENT_DISCONNECTED,
                                                 68000000LL);
    late_disconnect.conn_handle = 9;
    step(&core, &mock, late_disconnect, 68000000LL);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    CHECK_INT(mock.ble_start_count, 2);
    CHECK_INT(mock.ble_stop_count, 1);
}

static void test_ble_pair_timeout(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000000);
    CHECK_INT(mock.ble_adv_start_count, 1);

    step(&core, &mock, make_event(RTEVT_BLE_PAIR_TIMEOUT, 2000000), 2000000);
    CHECK_INT(core.ble.state, BLE_FSM_ADVERTISING);
    CHECK_INT(mock.ble_adv_refresh_count, 1);

    connect_current_advertisement(&core, &mock, 11, 3000000);
    runtime_event_t timeout = make_event(RTEVT_BLE_PAIR_TIMEOUT, 4000000);
    timeout.bool_value = true;
    step(&core, &mock, timeout, 4000000);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);
    CHECK_INT(mock.ble_disconnect_count, 1);

    runtime_core_t second;
    mock_t second_mock;
    memset(&second_mock, 0, sizeof(second_mock));
    init_core(&second, false, true);
    step(&second, &second_mock,
         make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&second, &second_mock, 1000000);
    connect_current_advertisement(&second, &second_mock, 12, 2000000);
    runtime_event_t authed_timeout = make_event(RTEVT_BLE_PAIR_TIMEOUT,
                                                3000000);
    authed_timeout.bool_value = false;
    step(&second, &second_mock, authed_timeout, 3000000);
    CHECK_INT(second.ble.state, BLE_FSM_CONNECTED);
    CHECK_INT(second_mock.ble_stop_count, 0);
}

static void test_restored_working_sleepable(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, true, true);

    /* A wake restores WORKING with the output still on, without replaying the
     * startup sequence. */
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    CHECK(core.load.output_on);
    CHECK_INT(core.ble.state, BLE_FSM_OFF);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    CHECK_INT(mock.load_on_count, 0);
    CHECK_INT(mock.ina_count, 0);

    power_snapshot_t snapshot = {
        .ble_state = core.ble.state,
        .load_state = core.load.state,
        .buzzer_state = core.buzzer.state,
    };
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_SLEEP_ALLOWED);

    snapshot.prevent_sleep_while_working = true;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_WORKING);

    /* After wake a press can beep and open BLE without toggling the output. */
    step(&core, &mock, thermal_press_event(6.5f, 1000000), 1000000);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    CHECK(high && core.buzzer.pattern == BUZZER_PATTERN_LOW_BATTERY);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    CHECK_INT(mock.load_on_count, 0);
    CHECK_INT(mock.load_off_count, 0);
}

static void test_power_manager(void) {
    power_snapshot_t snapshot = {
        .ble_state = BLE_FSM_OFF,
        .load_state = LOAD_FSM_IDLE,
        .buzzer_state = BUZZER_FSM_IDLE,
    };
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_SLEEP_ALLOWED);
    CHECK(power_manager_can_sleep(&snapshot));

    snapshot.load_state = LOAD_FSM_WORKING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_SLEEP_ALLOWED);

    snapshot.load_state = LOAD_FSM_STARTING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot),
              POWER_BLOCK_LOAD_TRANSITION);
    snapshot.load_state = LOAD_FSM_STOPPING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot),
              POWER_BLOCK_LOAD_TRANSITION);
    snapshot.load_state = LOAD_FSM_IDLE;

    snapshot.ble_state = BLE_FSM_STARTING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_ADVERTISING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_CONNECTED;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_STOPPING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_ERROR;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_OFF;

    snapshot.buzzer_state = BUZZER_FSM_FAULT;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BUZZER);
    snapshot.buzzer_state = BUZZER_FSM_BEEPING;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_BUZZER);
    snapshot.buzzer_state = BUZZER_FSM_IDLE;

    snapshot.action_pending = true;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_ACTION);
    snapshot.action_pending = false;
    snapshot.event_pending = true;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot), POWER_BLOCK_EVENT);
    snapshot.event_pending = false;
    snapshot.critical_pending = true;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot),
              POWER_BLOCK_CRITICAL);
}

static void test_thermal_edge_and_window(void) {
    load_state_t state = {0};
    const load_policy_t policy = {
        .button_delta_c = 2.0f,
        .idle_current_ma = 100.0f,
        .idle_timeout_us = 300000000LL,
        .require_new_press = true,
    };
    for (int i = 0; i < 5; ++i) {
        (void)load_state_update_button(&state, &policy, 25.0f);
    }
    CHECK(load_state_update_button(&state, &policy, 27.0f));
    CHECK(!load_state_update_button(&state, &policy, 27.0f));
    CHECK(!load_state_update_button(&state, &policy, NAN));
    CHECK(state.button_was_pressed);
    CHECK(!load_state_update_button(&state, &policy, 25.0f));

    connect_window_t window = {0};
    connect_window_open(&window, 1000000);
    CHECK_INT(connect_window_remaining_ms(&window, 1000000), 60000);
    CHECK(connect_window_blocks_sleep(&window, 1000000, false));
    CHECK(connect_window_blocks_sleep(&window, 61000000, true));
    CHECK(!connect_window_blocks_sleep(&window, 61000000, false));
}

static void test_action_queue_full_load_on(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    uint32_t operation_id = core.load.operation_id;
    step(&core, &mock,
         action_failed_event(RCMD_LOAD_OUTPUT_ON, operation_id, 0,
                             MEASURE_PERIODIC, -1, 1000), 1000);

    CHECK_INT(core.load.state, LOAD_FSM_STARTING);
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000000), 1000000);
    CHECK_INT(mock.load_on_count, 2);
    for (int i = 1; i <= 3; ++i) {
        step(&core, &mock, load_failed_event(true, core.load.operation_id, 1000000+i),
             1000000+i);
    }
    CHECK_INT(core.load.state, LOAD_FSM_ERROR);
    CHECK_INT(count_command(&mock, RCMD_LOAD_OUTPUT_RESTORE_ON, core.load.operation_id), 1);
    CHECK(!core.load.output_on);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    CHECK_INT(mock.ina_count, 0);
}

static void test_action_queue_full_load_off(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, true, true);

    step(&core, &mock, ina_event(true, 1, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 0), 0);
    step(&core, &mock, ina_event(true, 2, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 300000000LL), 300000000LL);
    uint32_t operation_id = core.load.operation_id;
    uint32_t request_id = core.shutdown.request_id;
    step(&core, &mock, ina_event(false, request_id, operation_id,
                                 MEASURE_SHUTDOWN, NAN, NAN, 300100000LL),
         300100000LL);
    CHECK_INT(core.load.state, LOAD_FSM_STOPPING);
    CHECK(core.load.output_on);

    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        step(&core, &mock,
             action_failed_event(RCMD_LOAD_OUTPUT_OFF, operation_id, 0,
                                 MEASURE_PERIODIC, -1,
                                 300200000LL + (int64_t)attempt), 300200000LL);
    }

    CHECK_INT(core.load.state, LOAD_FSM_ERROR);
    CHECK(core.load.output_on);
}

static void test_ble_action_submission_failures(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);
    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    uint32_t start_id = core.ble.operation_id;

    step(&core, &mock,
         action_failed_event(RCMD_BLE_START, start_id, 0, MEASURE_PERIODIC,
                             -1, 1000), 1000);
    CHECK_INT(core.ble.state, BLE_FSM_STOPPING);
    CHECK_INT(mock.ble_stop_count, 1);
}

static void test_ble_disconnect_submission_failure(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    ble_ready(&core, &mock, 1000);
    runtime_event_t connected = make_event(RTEVT_CLIENT_CONNECTED, 1100);
    connected.operation_id = core.ble.operation_id;
    connected.request_id = core.ble.adv_request_id;
    connected.conn_handle = 7;
    step(&core, &mock, connected, 1100);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);

    uint32_t operation_id = core.ble.operation_id;
    runtime_event_t timeout = make_event(RTEVT_BLE_PAIR_TIMEOUT, 1200);
    timeout.bool_value = true;
    step(&core, &mock, timeout, 1200);
    CHECK_INT(mock.ble_disconnect_count, 1);
    step(&core, &mock,
         action_failed_event(RCMD_BLE_DISCONNECT, operation_id, 0,
                            MEASURE_PERIODIC, -1, 1300), 1300);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);
    CHECK_INT(mock.ble_stop_count, 0);
}

static void test_event_bus_fault_does_not_change_ble_lifecycle(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);
    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    step(&core, &mock,
         load_ack_event(true, core.load.operation_id, 1), 1);
    step(&core, &mock, make_event(RTEVT_EVENT_BUS_FAULT, 1), 1);

    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    CHECK(core.load.output_on);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    CHECK_INT(core.ble.state, BLE_FSM_STARTING);
    power_snapshot_t snapshot = {
        .ble_state = core.ble.state,
        .load_state = core.load.state,
        .buzzer_state = core.buzzer.state,
    };
    CHECK_INT(power_manager_sleep_block_reason(&snapshot),
              POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_OFF;
    snapshot.action_pending = core.startup.request_id != 0;
    CHECK_INT(power_manager_sleep_block_reason(&snapshot),
              POWER_BLOCK_ACTION);
}

static void test_load_gpio_deadlines_retry_missing_ack(void) {
    runtime_core_t startup;
    mock_t startup_mock;
    memset(&startup_mock, 0, sizeof(startup_mock));
    init_core(&startup, false, true);
    step(&startup, &startup_mock,
         make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    uint32_t startup_operation = startup.load.operation_id;
    step(&startup, &startup_mock, make_event(RTEVT_DEADLINE_CHECK, 1000000),
         1000000);
    CHECK_INT(count_command(&startup_mock, RCMD_LOAD_OUTPUT_VERIFY,
                            startup_operation), 1);
    step(&startup, &startup_mock,
         load_verified_event(true, false, startup_operation, 0, 1000100),
         1000100);
    CHECK_INT(startup_mock.load_on_count, 2);
    CHECK(startup_mock.last_load_on_op != startup_operation);

    runtime_core_t shutdown;
    mock_t shutdown_mock;
    memset(&shutdown_mock, 0, sizeof(shutdown_mock));
    init_core(&shutdown, true, true);
    step(&shutdown, &shutdown_mock,
         ina_event(true, 1, 0, MEASURE_PERIODIC, 12.0f, 50.0f, 0), 0);
    step(&shutdown, &shutdown_mock,
         ina_event(true, 2, 0, MEASURE_PERIODIC, 12.0f, 50.0f,
                   300000000LL), 300000000LL);
    uint32_t shutdown_operation = shutdown.load.operation_id;
    uint32_t request_id = shutdown.shutdown.request_id;
    step(&shutdown, &shutdown_mock,
         ina_event(true, request_id, shutdown_operation, MEASURE_SHUTDOWN,
                   12.0f, 50.0f, 300001000LL), 300001000LL);
    CHECK_INT(shutdown_mock.load_off_count, 1);
    step(&shutdown, &shutdown_mock,
         make_event(RTEVT_DEADLINE_CHECK, 301001000LL), 301001000LL);
    CHECK_INT(count_command(&shutdown_mock, RCMD_LOAD_OUTPUT_VERIFY,
                            shutdown_operation), 1);
    step(&shutdown, &shutdown_mock,
         load_verified_event(false, false, shutdown_operation, 0,
                             301001100LL), 301001100LL);
    CHECK_INT(shutdown_mock.load_off_count, 1);
    step(&shutdown, &shutdown_mock,
         load_ack_event(false, shutdown_operation, 301002000LL), 301002000LL);
    CHECK_INT(shutdown.load.state, LOAD_FSM_ERROR);
}

static void test_lost_load_on_ack_recovers_by_gpio_readback(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_POWER_ON, 0), 0);
    uint32_t operation_id = core.load.operation_id;
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000000), 1000000);
    CHECK_INT(count_command(&mock, RCMD_LOAD_OUTPUT_VERIFY, operation_id), 1);
    CHECK_INT(mock.items[mock.count - 1].bool_value, 1);
    CHECK_INT(mock.load_on_count, 1);
    CHECK_INT(core.load.state, LOAD_FSM_STARTING);
    CHECK_INT(mock.ina_count, 0);

    step(&core, &mock,
         load_verified_event(true, true, operation_id, 0, 1000100), 1000100);
    CHECK(core.load.output_on);
    CHECK_INT(mock.ina_count, 1);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    step(&core, &mock,
         load_verified_event(true, true, operation_id, 0, 1000200), 1000200);
    CHECK_INT(mock.ina_count, 1);
}

static void test_lost_load_off_ack_recovers_without_replaying_buzzer(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, true, true);

    step(&core, &mock, ina_event(true, 9101, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 0), 0);
    step(&core, &mock, ina_event(true, 9102, 0, MEASURE_PERIODIC,
                                 12.0f, 50.0f, 300000000LL), 300000000LL);
    uint32_t operation_id = core.load.operation_id;
    uint32_t request_id = mock.ina[mock.ina_count - 1].request_id;
    step(&core, &mock,
         ina_event(true, request_id, operation_id, MEASURE_SHUTDOWN,
                   12.0f, 50.0f, 300001000LL), 300001000LL);
    CHECK_INT(mock.load_off_count, 1);
    int beeps_before_recovery = core.buzzer.operation_id;

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 301001000LL),
         301001000LL);
    CHECK_INT(count_command(&mock, RCMD_LOAD_OUTPUT_VERIFY, operation_id), 1);
    CHECK_INT(mock.items[mock.count - 1].bool_value, 0);
    step(&core, &mock,
         load_verified_event(false, true, operation_id, 0, 301002000LL),
         301002000LL);
    CHECK_INT(core.load.state, LOAD_FSM_IDLE);
    CHECK(!core.load.output_on);
    CHECK_INT(core.buzzer.operation_id, beeps_before_recovery);

    power_snapshot_t snapshot = {
        .ble_state = BLE_FSM_OFF,
        .load_state = core.load.state,
        .buzzer_state = core.buzzer.state,
    };
    CHECK(power_manager_can_sleep(&snapshot));
}

static void test_gpio_verify_retries_and_ignores_stale_or_wrong_results(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);

    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    uint32_t operation_id = core.load.operation_id;
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000000), 1000000);
    step(&core, &mock,
         load_verified_event(true, true, operation_id + 1U, 0, 1000100),
         1000100);
    step(&core, &mock,
         load_verified_event(false, true, operation_id, 0, 1000200),
         1000200);
    CHECK_INT(mock.ina_count, 0);
    CHECK(!core.load.output_on);

    step(&core, &mock,
         load_verified_event(true, false, operation_id, 0, 1000300),
         1000300);
    CHECK_INT(mock.load_on_count, 2);
    CHECK_INT(core.load.state, LOAD_FSM_STARTING);

    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 2000300), 2000300);
    operation_id = core.load.operation_id;
    CHECK_INT(count_command(&mock, RCMD_LOAD_OUTPUT_VERIFY, operation_id), 1);
    step(&core, &mock,
         load_verified_event(true, true, operation_id, 0, 2000400), 2000400);
    CHECK_INT(mock.ina_count, 1);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
}

static void test_lost_gpio_verification_result_is_bounded(void) {
    runtime_core_t core;
    mock_t mock;
    memset(&mock, 0, sizeof(mock));
    init_core(&core, false, true);
    step(&core, &mock, make_event(RTEVT_THERMAL_BUTTON_PRESSED, 0), 0);
    uint32_t operation_id = core.load.operation_id;

    for (int attempt = 0; attempt < 24 &&
         core.load.state == LOAD_FSM_STARTING; ++attempt) {
        int64_t now = 1000000LL + (int64_t)attempt * 1000000LL;
        step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, now), now);
    }
    CHECK_INT(core.load.state, LOAD_FSM_ERROR);
    CHECK_INT(mock.ina_count, 0);
    CHECK(count_command(&mock, RCMD_LOAD_OUTPUT_VERIFY, operation_id) > 0);
}

typedef void (*test_fn_t)(void);

typedef struct {
    const char *name;
    test_fn_t fn;
} test_case_t;

static void test_thirty_minute_ride_without_consumption_keeps_output_on(void) {
    runtime_core_t core;
    mock_t mock = {0};
    runtime_core_init(&core, &k_load_config, &k_buzzer_config, &k_ble_config,
                      true, false, 0, false, false, 0);
    /* Unknown wheel state must not allow shutdown, even after five minutes. */
    step(&core, &mock, ina_event(true, 1, 0, MEASURE_PERIODIC,
                                12, 0, 1000000), 1000000);
    step(&core, &mock, ina_event(true, 2, 0, MEASURE_PERIODIC,
                                12, 0, 301000000), 301000000);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    CHECK_INT(mock.ina_count, 0); /* No shutdown measurement requested. */

    int64_t now = 302000000;
    for (int cycle = 0; cycle < 360; ++cycle, now += 5000000) {
        step(&core, &mock, make_event(RTEVT_WHEEL_MOTION_CONFIRMED, now), now);
        CHECK(!core.load.low_current_pending);
        step(&core, &mock, ina_event(true, cycle + 10, 0, MEASURE_PERIODIC,
                                    12, 0, now + 1), now + 1);
        CHECK_INT(core.load.state, LOAD_FSM_WORKING);
        CHECK(core.load.output_on);
        CHECK(!core.load.wheel_stopped);
    }
    CHECK_INT(mock.load_on_count, 0);
    CHECK_INT(mock.load_off_count, 0);
    CHECK_INT(core.buzzer.operation_id, 0);

    /* Stopping still allows the normal low-current shutdown after its delay. */
    step(&core, &mock, make_event(RTEVT_WHEEL_STOP_CONFIRMED, now), now);
    int64_t since = core.load.low_current_since_us;
    int64_t due = since + k_load_config.low_current_timeout_us;
    step(&core, &mock, ina_event(true, 500, 0, MEASURE_PERIODIC,
                                12, 0, due - 1), due - 1);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    step(&core, &mock, ina_event(true, 501, 0, MEASURE_PERIODIC,
                                12, 0, due), due);
    CHECK_INT(core.load.state, LOAD_FSM_STOPPING);
}

static void test_sleep_does_not_restore_unconfirmed_stop(void) {
    runtime_core_t core;
    mock_t mock = {0};
    runtime_core_init(&core, &k_load_config, &k_buzzer_config, &k_ble_config,
                      true, true, 1000000, false, false, 0);
    step(&core, &mock, ina_event(true, 1, 0, MEASURE_PERIODIC,
                                12, 0, 400000000), 400000000);
    CHECK_INT(core.load.state, LOAD_FSM_WORKING);
    CHECK(core.load.low_current_pending);
    CHECK(!core.load.wheel_stopped);
    step(&core, &mock, make_event(RTEVT_WHEEL_MOTION_CONFIRMED, 400000001),
         400000001);
    CHECK(!core.load.low_current_pending);
    CHECK_INT(mock.load_on_count, 0);
    CHECK_INT(mock.load_off_count, 0);
    CHECK_INT(core.buzzer.operation_id, 0);
}

static void test_need_charging_preserves_buzzer_and_client(void) {
    runtime_core_t core;
    load_fsm_config_t load = {
        .low_current_ma = 100, .low_voltage_v = 6.6f,
        .need_charging_confirm_us = 5000000,
    };
    buzzer_fsm_config_t buzzer = {
        .enabled = true, .threshold_mv = 6600,
        .button_ms = 300, .combined_ms = 600, .low_ms = 300,
    };
    runtime_core_init(&core, &load, &buzzer, NULL, true,
                      false, 0, false, false, 0);
    init_player(&core);
    core.ble.state = BLE_FSM_CONNECTED;
    core.ble.conn_handle = 1;
    core.load.wheel_stopped = true;
    runtime_event_t sample = runtime_event_make(RTEVT_INA_SAMPLE_OK, 1000000);
    sample.context = MEASURE_PERIODIC;
    sample.voltage_v = 2.14f;
    sample.current_ma = 0.5f;
    runtime_command_list_t commands;
    runtime_command_list_init(&commands);
    runtime_core_step(&core, &sample, 1000000, &commands);

    fake_time = 1900000;
    CHECK(buzzer_try_play(&core.buzzer, &buzzer, BUZZER_PATTERN_WARNING, fake_time));
    sample.timestamp_us = 6000000;
    runtime_command_list_init(&commands);
    runtime_core_step(&core, &sample, 2000000, &commands);
    CHECK_INT(core.load.state, LOAD_FSM_NEED_CHARGING);
    CHECK(core.load.charging_end_us == 606000000LL);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_BEEPING);
    finish_phase(&core);
    runtime_event_t press = runtime_event_make(RTEVT_THERMAL_BUTTON_PRESSED, 7000000);
    press.voltage_v = 2.14f;
    runtime_command_list_init(&commands);
    runtime_core_step(&core, &press, 7000000, &commands);
    CHECK_INT(core.load.state, LOAD_FSM_NEED_CHARGING);
    CHECK_INT(core.buzzer.state, BUZZER_FSM_IDLE);
    CHECK_INT(core.ble.state, BLE_FSM_CONNECTED);
    CHECK_INT(core.ble.conn_handle, 1);
    CHECK_INT(commands.count, 0);
}


static void test_unrecognized_reboot(void) {
    runtime_core_t core;
    mock_t mock = {0};
    init_core(&core, false, true);
    step(&core, &mock, make_event(RTEVT_UNRECOGNIZED_REBOOT, 1), 1);
    CHECK_INT(mock.count, 1);
    CHECK_INT(mock.items[0].kind, RCMD_LOAD_OUTPUT_RESTORE_ON);
    CHECK(mock.items[0].bool_value && !core.load.output_on);
    uint32_t first = mock.items[0].operation_id;
    step(&core, &mock, load_failed_event(true, first, 2), 2);
    CHECK_INT(core.load.state, LOAD_FSM_ERROR);
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000001), 1000001);
    CHECK_INT(mock.count, 1);
    step(&core, &mock, make_event(RTEVT_DEADLINE_CHECK, 1000002), 1000002);
    CHECK_INT(mock.count, 2);
    CHECK_INT(mock.items[1].kind, RCMD_LOAD_OUTPUT_RESTORE_ON);
    uint32_t retry = mock.items[1].operation_id;
    CHECK(retry != first);
    step(&core, &mock, load_ack_event(true, first, 1000003), 1000003);
    CHECK_INT(core.load.state, LOAD_FSM_ERROR);
    step(&core, &mock, load_ack_event(true, retry, 1000004), 1000004);
    CHECK(core.load.state == LOAD_FSM_WORKING && core.load.output_on);
    CHECK_INT(mock.count, 2);
    CHECK(!core.startup.request_id && !core.buzzer.operation_id && !high);
    CHECK_INT(core.ble.state, BLE_FSM_OFF);
}

static void test_poweron_and_startup(void) {
    for (esp_reset_reason_t reason = ESP_RST_UNKNOWN; reason <= ESP_RST_CPU_LOCKUP; ++reason) {
        for (int valid = 0; valid <= 1; ++valid) {
            bool first = true;
            runtime_event_kind_t expected = reason == ESP_RST_POWERON ? RTEVT_POWER_ON :
                reason == ESP_RST_DEEPSLEEP && valid ? RTEVT_NONE : RTEVT_UNRECOGNIZED_REBOOT;
            CHECK_INT(runtime_take_boot_event(&first, reason, valid), expected);
            CHECK_INT(runtime_take_boot_event(&first, reason, valid), RTEVT_NONE);
        }
    }

    for (int source = 0; source < 3; ++source) {
        runtime_core_t c;
        mock_t m = {0};
        init_core(&c, false, true);
        if (source == 0) {
            step(&c, &m, make_event(RTEVT_POWER_ON, 1), 1);
        } else if (source == 1) {
            step(&c, &m, thermal_press_event(NAN, 1), 1);
        }
        step(&c, &m, make_event(RTEVT_WHEEL_MOTION_CONFIRMED, 2), 2);
        CHECK_INT(m.load_on_count, 1);
        CHECK_INT(m.ble_start_count, source != 2);
        CHECK_INT(m.ina_count, 0);
        uint32_t id = c.load.operation_id;
        step(&c, &m, load_ack_event(true, id + 1, 3), 3);
        CHECK_INT(m.ina_count, 0);
        step(&c, &m, load_ack_event(true, id, 4), 4);
        CHECK_INT(c.load.state, LOAD_FSM_WORKING);
        CHECK_INT(m.ina_count, 1);
        CHECK_INT(m.ina[0].context, MEASURE_STARTUP);
        CHECK_INT(c.buzzer.state, BUZZER_FSM_IDLE);
        step(&c, &m, load_ack_event(true, id, 5), 5);
        CHECK_INT(m.ina_count, 1);
        uint32_t req = c.startup.request_id;
        step(&c, &m, ina_event(true, req, id, MEASURE_PERIODIC, 6, 200, 6), 6);
        step(&c, &m, ina_event(true, req + 1, id, MEASURE_STARTUP, 6, 200, 7), 7);
        step(&c, &m, ina_event(true, req, id + 1, MEASURE_STARTUP, 6, 200, 8), 8);
        CHECK(!high && c.startup.request_id == req);
        step(&c, &m, ina_event(true, req, id, MEASURE_STARTUP, 7, 200, 9), 9);
        CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_NORMAL);
        CHECK_INT(c.buzzer.on_ms, 500);
        finish_phase(&c);
        step(&c, &m, ina_event(true, req, id, MEASURE_STARTUP, 6, 200, 600000), 600000);
        CHECK(!high && c.buzzer.operation_id == 1);
        /* Even a misrouted system event cannot act as a press while WORKING. */
        step(&c, &m, make_event(RTEVT_POWER_ON, 600001), 600001);
        CHECK(!high && c.buzzer.operation_id == 1);
        CHECK_INT(m.load_on_count, 1);
        CHECK_INT(m.ina_count, 1);
    }
}

static void test_sample_errors_and_disable(void) {
    for (int scenario = 0; scenario < 7; ++scenario) {
        runtime_core_t c;
        mock_t m = {0};
        init_core(&c, false, scenario != 6);
        step(&c, &m, make_event(RTEVT_POWER_ON, 1), 1);
        uint32_t op = c.load.operation_id;
        step(&c, &m, load_ack_event(true, op, 2), 2);
        uint32_t id = c.startup.request_id;
        CHECK(id != 0);
        int64_t due = c.startup.deadline_us;
        runtime_event_t sample = ina_event(scenario != 1, id, op, MEASURE_STARTUP,
                                           scenario == 2 ? NAN : 6, 0, 3);
        if (scenario == 3)
            sample = action_failed_event(RCMD_INA_REQUEST, op, id, MEASURE_STARTUP, -1, 3);
        if (scenario != 4) step(&c, &m, sample, scenario == 5 ? due : 3);
        if (scenario == 4 || scenario == 5) {
            step(&c, &m, make_event(RTEVT_DEADLINE_CHECK, due), due);
            step(&c, &m, sample, due + 1);
        }
        CHECK_INT(c.startup.request_id, 0);
        CHECK_INT(c.load.state, LOAD_FSM_WORKING);
        CHECK_INT(c.buzzer.operation_id, scenario != 6);
        if (!scenario) CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_LOW_BATTERY &&
                             c.buzzer.on_ms == 1500);
        else if (scenario != 6) CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_ERROR);
        else CHECK(!high);
    }
}

static void test_busy_entire_pattern_and_sleep(void) {
    runtime_core_t c;
    init_core(&c, false, true);
    fake_time = 1;
    CHECK(buzzer_try_play(&c.buzzer, &c.buzzer_config, BUZZER_PATTERN_ERROR, 1));
    power_snapshot_t snapshot = {.load_state = LOAD_FSM_IDLE, .ble_state = BLE_FSM_OFF};
    for (int i = 0; i < 5; ++i) {
        CHECK(high == !(i % 2));
        CHECK_INT(c.buzzer.phase_deadline_us - fake_time, 150000);
        for (int j = 0; j < 1000; ++j)
            CHECK(!buzzer_try_play(&c.buzzer, &c.buzzer_config, BUZZER_PATTERN_WARNING, fake_time));
        snapshot.buzzer_state = buzzer_fsm_state(&c.buzzer);
        CHECK(!power_manager_can_sleep(&snapshot));
        CHECK_INT(c.buzzer.operation_id, 1);
        c.buzzer_config.error_on_ms = 9;
        c.buzzer_config.error_off_ms = 8;
        finish_phase(&c);
    }
    snapshot.buzzer_state = buzzer_fsm_state(&c.buzzer);
    CHECK(power_manager_can_sleep(&snapshot));
    CHECK(!armed && !high);
    CHECK(!buzzer_try_play(&c.buzzer, &c.buzzer_config, BUZZER_PATTERN_WARNING, 10));
    for (int state = LOAD_FSM_IDLE; state <= LOAD_FSM_NEED_CHARGING; ++state) {
        c.load.state = state;
        CHECK(buzzer_try_play(&c.buzzer, &c.buzzer_config, BUZZER_PATTERN_NORMAL, ++fake_time));
        finish_phase(&c);
    }
}

static void test_shutdown_does_not_wait(void) {
    for (int scenario = 0; scenario < 6; ++scenario) {
        runtime_core_t c;
        mock_t m = {0};
        init_core(&c, true, true);
        step(&c, &m, ina_event(true, 1, 0, MEASURE_PERIODIC, 12, 0, 1), 1);
        if (scenario == 1) step(&c, &m, thermal_press_event(12, 300000000), 300000000);
        step(&c, &m, ina_event(true, 2, 0, MEASURE_PERIODIC, 12, 0, 300000001), 300000001);
        CHECK_INT(c.load.state, LOAD_FSM_STOPPING);
        CHECK_INT(m.ina_count, 1);
        CHECK_INT(m.load_off_count, 1);
        CHECK_INT(m.items[m.last_load_off_index - 1].context, MEASURE_SHUTDOWN);
        uint32_t id = c.load.operation_id;
        uint32_t req = c.shutdown.request_id;
        if (scenario == 4) {
            step(&c, &m, make_event(RTEVT_DEADLINE_CHECK, 301500002), 301500002);
        } else if (scenario == 5) {
            step(&c, &m, action_failed_event(RCMD_INA_REQUEST, id, req,
                 MEASURE_SHUTDOWN, -1, 300000002), 300000002);
        } else {
            step(&c, &m, ina_event(scenario != 2, req, id, MEASURE_SHUTDOWN,
                 scenario == 3 ? 12 : 6, 0, 300000002), 300000002);
        }
        CHECK_INT(c.shutdown.request_id, 0);
        CHECK_INT(m.load_off_count, 1);
        int64_t ack_us = scenario == 4 ? 301500003 : 300000003;
        step(&c, &m, load_ack_event(false, id, ack_us), ack_us);
        CHECK_INT(c.load.state, LOAD_FSM_IDLE);
        CHECK(high == (scenario < 2));
        if (scenario < 2) {
            CHECK_INT(c.buzzer.pattern, scenario ? BUZZER_PATTERN_NORMAL : BUZZER_PATTERN_WARNING);
            finish_phase(&c);
            CHECK(!high && c.buzzer.operation_id == 1);
        }
    }
}

static void test_warning_busy_and_reordered(void) {
    for (int scenario = 0; scenario < 3; ++scenario) {
        runtime_core_t c;
        mock_t m = {0};
        init_core(&c, true, true);
        runtime_event_t low = ina_event(true, 1, 0, MEASURE_PERIODIC, 6, 200, 1);
        step(&c, &m, low, 1);
        step(&c, &m, low, 10000001);
        CHECK(!high);
        if (scenario) step(&c, &m, thermal_press_event(6, 10000002), 10000002);
        low.monotonic_timestamp_us = 10000003;
        if (scenario == 2) finish_phase(&c);
        step(&c, &m, low, scenario == 2 ? 12000000 : 10000003);
        CHECK(c.warning.low_alerted);
        if (scenario != 2) {
            CHECK_INT(c.buzzer.pattern, scenario ? BUZZER_PATTERN_LOW_BATTERY : BUZZER_PATTERN_WARNING);
            finish_phase(&c);
        }
        low.monotonic_timestamp_us = 0;
        step(&c, &m, low, 20000000);
        CHECK(!high && c.buzzer.operation_id == 1);
        step(&c, &m, ina_event(false, 2, 0, MEASURE_PERIODIC, NAN, NAN, 21000000), 21000000);
        CHECK(!c.warning.low_pending);
        step(&c, &m, low, 22000000);
        step(&c, &m, low, 33000000);
        CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_WARNING);
    }
}

/* Represent the production phase spinlock with a real host mutex. */
static pthread_mutex_t phase_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t simultaneous;
static void lock_phase(void) { pthread_mutex_lock(&phase_mutex); }
static void unlock_phase(void) { pthread_mutex_unlock(&phase_mutex); }

static void *contend(void *arg) {
    pthread_barrier_wait(&simultaneous);
    return buzzer_try_play(arg, &k_buzzer_config, BUZZER_PATTERN_ERROR, 10)
           ? arg : NULL;
}

static void test_concurrent_admission(void) {
    buzzer_io_t concurrent = io;
    concurrent.lock = lock_phase;
    concurrent.unlock = unlock_phase;
    buzzer_fsm_t owner = {0};
    armed = false;
    fake_time = 1;
    CHECK(buzzer_fsm_init(&owner, &concurrent));
    fake_time = 10;
    enum { N = 16 };
    pthread_t threads[N];
    CHECK_INT(pthread_barrier_init(&simultaneous, NULL, N), 0);
    for (int i = 0; i < N; ++i) {
        CHECK_INT(pthread_create(&threads[i], NULL, contend, &owner), 0);
    }
    int accepted = 0;
    for (int i = 0; i < N; ++i) {
        void *result = NULL;
        CHECK_INT(pthread_join(threads[i], &result), 0);
        if (result) ++accepted;
    }
    pthread_barrier_destroy(&simultaneous);
    CHECK_INT(accepted, 1);
    CHECK_INT(owner.operation_id, 1);
    CHECK(high && armed);
}

static void test_busy_during_startup_and_shutdown_sample(void) {
    runtime_core_t c;
    mock_t m = {0};
    init_core(&c, false, true);
    step(&c, &m, thermal_press_event(12, 1), 1);
    step(&c, &m, load_ack_event(true, c.load.operation_id, 2), 2);
    uint32_t req = c.startup.request_id;
    step(&c, &m, thermal_press_event(12, 3), 3);
    CHECK_INT(c.buzzer.pattern, BUZZER_PATTERN_NORMAL);
    runtime_event_t response = ina_event(true, req, c.load.operation_id,
                                          MEASURE_STARTUP, 6, 200, 4);
    response.monotonic_timestamp_us = 4;
    finish_phase(&c);
    CHECK(runtime_measurement_matches(&c, &response, 600000));
    step(&c, &m, response, 600000);
    CHECK(!high && c.startup.request_id == 0);
    CHECK_INT(c.load.state, LOAD_FSM_WORKING);
    CHECK_INT(c.buzzer.operation_id, 1);

    step(&c, &m, ina_event(true, 1, 0, MEASURE_PERIODIC, 12, 0, 1000000), 1000000);
    step(&c, &m, thermal_press_event(12, 300999999), 300999999);
    step(&c, &m, ina_event(true, 2, 0, MEASURE_PERIODIC, 12, 0, 301000000), 301000000);
    CHECK_INT(m.load_off_count, 1);
    CHECK(c.shutdown.request_id && high);
    finish_phase(&c);
    response = ina_event(true, c.shutdown.request_id, c.load.operation_id,
                         MEASURE_SHUTDOWN, 6, 0, 301000001);
    response.monotonic_timestamp_us = 301000001;
    step(&c, &m, response, 301600000);
    CHECK(!high && c.shutdown.request_id == 0);
    CHECK_INT(c.buzzer.operation_id, 2);
}

static void test_startup_cue_uses_result_time(void) {
    for (int scenario = 0; scenario < 4; ++scenario) {
        runtime_core_t c;
        mock_t m = {0};
        init_core(&c, false, true);
        step(&c, &m, thermal_press_event(12, 1), 1);
        step(&c, &m, load_ack_event(true, c.load.operation_id, 2), 2);
        uint32_t req = c.startup.request_id;
        int64_t due = c.startup.deadline_us;
        /* The button cue ends before the sample or timeout in cases 0-2.
         * In case 3 the deadline expires while it plays, but polling is late. */
        int64_t press = scenario == 3 ? due - 100000 : 3;
        step(&c, &m, thermal_press_event(12, press), press);
        finish_phase(&c);
        CHECK(!high && c.startup.request_id == req);
        if (scenario < 2) {
            runtime_event_t result = ina_event(scenario == 0, req, c.load.operation_id,
                                               MEASURE_STARTUP, 6, 200, 600000);
            result.monotonic_timestamp_us = 600000;
            step(&c, &m, result, 610000);
        } else {
            step(&c, &m, make_event(RTEVT_DEADLINE_CHECK, due + 500000), due + 500000);
        }
        CHECK_INT(c.startup.request_id, 0);
        CHECK_INT(c.buzzer.pattern, scenario == 0 ? BUZZER_PATTERN_LOW_BATTERY :
                  scenario == 3 ? BUZZER_PATTERN_NONE : BUZZER_PATTERN_ERROR);
        CHECK(high == (scenario != 3));
        CHECK_INT(c.buzzer.operation_id, scenario == 3 ? 1 : 2);
        CHECK_INT(c.load.state, LOAD_FSM_WORKING);
    }
}

static void test_shutdown_warning_after_intervening_cue(void) {
    runtime_core_t c;
    mock_t m = {0};
    init_core(&c, true, true);
    step(&c, &m, ina_event(true, 1, 0, MEASURE_PERIODIC, 12, 0, 1), 1);
    step(&c, &m, thermal_press_event(12, 300000000), 300000000);
    step(&c, &m, ina_event(true, 2, 0, MEASURE_PERIODIC, 12, 0, 300000001), 300000001);
    CHECK(c.shutdown.request_id && high);
    finish_phase(&c);
    runtime_event_t low = ina_event(true, c.shutdown.request_id, c.load.operation_id,
                                    MEASURE_SHUTDOWN, 6, 0, 300600000);
    low.monotonic_timestamp_us = 300600000;
    step(&c, &m, low, 300610000);
    CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_WARNING);
    CHECK_INT(c.shutdown.request_id, 0);
    CHECK_INT(m.load_off_count, 1);
}

static void test_sleep_resume_and_real_button(void) {
    load_state_t history = {0};
    const load_policy_t policy = {.button_delta_c = 2, .require_new_press = true};
    for (int i = 0; i < 5; ++i)
        CHECK(!load_state_update_button(&history, &policy, 25));
    CHECK(load_state_update_button(&history, &policy, 28));
    load_state_t restored = history;
    bool first = true;
    CHECK_INT(runtime_take_boot_event(&first, ESP_RST_DEEPSLEEP, true), RTEVT_NONE);
    CHECK(!load_state_update_button(&restored, &policy, 28));
    CHECK(!load_state_update_button(&restored, &policy, 25));
    CHECK(load_state_update_button(&restored, &policy, 29));

    runtime_core_t c;
    mock_t m = {0};
    init_core(&c, false, true);
    step(&c, &m, thermal_press_event(NAN, 1), 1);
    CHECK_INT(m.load_on_count, 1);
    CHECK_INT(m.ble_start_count, 1);
    /* Light sleep resumes the same task even if its reset reason is POWERON. */
    CHECK_INT(runtime_take_boot_event(&first, ESP_RST_POWERON, false), RTEVT_NONE);
}

static void test_busy_on_ack_and_repeated_presses(void) {
    runtime_core_t c;
    mock_t m = {0};
    init_core(&c, false, true);
    step(&c, &m, make_event(RTEVT_POWER_ON, 1), 1);
    CHECK(buzzer_try_play(&c.buzzer, &c.buzzer_config, BUZZER_PATTERN_WARNING, 1));
    uint32_t op = c.load.operation_id;
    step(&c, &m, load_ack_event(true, op, 2), 2);
    CHECK_INT(c.load.state, LOAD_FSM_WORKING);
    CHECK_INT(m.ina_count, 1);
    step(&c, &m, ina_event(true, c.startup.request_id, op, MEASURE_STARTUP,
                            12, 0, 3), 3);
    for (int i = 4; i < 204; ++i) step(&c, &m, thermal_press_event(6, i), i);
    CHECK_INT(c.buzzer.pattern, BUZZER_PATTERN_WARNING);
    finish_phase(&c);
    step(&c, &m, make_event(RTEVT_DEADLINE_CHECK, 2000000), 2000000);
    CHECK(!high && c.buzzer.operation_id == 1 && !c.startup.request_id);
    step(&c, &m, thermal_press_event(NAN, 2000001), 2000001);
    CHECK(high && c.buzzer.pattern == BUZZER_PATTERN_NORMAL);
}

static const test_case_t k_tests[] = {
    {"startup_cue_uses_result_time", test_startup_cue_uses_result_time},
    {"shutdown_warning_after_intervening_cue", test_shutdown_warning_after_intervening_cue},
    {"sleep_resume_and_real_button", test_sleep_resume_and_real_button},
    {"busy_on_ack_and_repeated_presses", test_busy_on_ack_and_repeated_presses},
    {"concurrent_admission", test_concurrent_admission},
    {"busy_during_startup_and_shutdown_sample", test_busy_during_startup_and_shutdown_sample},
    {"periodic_failures_silent", test_periodic_failures_silent},
    {"independent_faults_preserve_load", test_independent_faults_preserve_load},
    {"load_gpio_failure_handling", test_load_gpio_failure_handling},
    {"invalid_current_resets_low_timer", test_invalid_current_resets_low_timer},
    {"ble_lazy_start_and_deadline", test_ble_lazy_start_and_deadline},
    {"ble_disconnect_completes_lifecycle", test_ble_disconnect_completes_lifecycle},
    {"ble_ready_reopens_on_press", test_ble_ready_reopens_on_press},
    {"ble_adv_complete_stops_host", test_ble_adv_complete_stops_host},
    {"ble_late_callbacks_ignored", test_ble_late_callbacks_ignored},
    {"ble_pair_timeout", test_ble_pair_timeout},
    {"restored_working_sleepable", test_restored_working_sleepable},
    {"power_manager", test_power_manager},
    {"thermal_edge_and_window", test_thermal_edge_and_window},
    {"action_queue_full_load_on", test_action_queue_full_load_on},
    {"action_queue_full_load_off", test_action_queue_full_load_off},
    {"ble_action_submission_failures", test_ble_action_submission_failures},
    {"ble_disconnect_submission_failure", test_ble_disconnect_submission_failure},
    {"event_bus_fault_does_not_change_ble_lifecycle", test_event_bus_fault_does_not_change_ble_lifecycle},
    {"load_gpio_deadlines_retry_missing_ack", test_load_gpio_deadlines_retry_missing_ack},
    {"lost_load_on_ack_recovers_by_gpio_readback", test_lost_load_on_ack_recovers_by_gpio_readback},
    {"lost_load_off_ack_recovers_without_replaying_buzzer", test_lost_load_off_ack_recovers_without_replaying_buzzer},
    {"gpio_verify_retries_and_ignores_stale_or_wrong_results", test_gpio_verify_retries_and_ignores_stale_or_wrong_results},
    {"lost_gpio_verification_result_is_bounded", test_lost_gpio_verification_result_is_bounded},
    {"thirty_minute_ride_without_consumption_keeps_output_on", test_thirty_minute_ride_without_consumption_keeps_output_on},
    {"sleep_does_not_restore_unconfirmed_stop", test_sleep_does_not_restore_unconfirmed_stop},
    {"need_charging_preserves_buzzer_and_client", test_need_charging_preserves_buzzer_and_client},
    {"unrecognized_reboot", test_unrecognized_reboot},
    {"poweron_and_startup", test_poweron_and_startup},
    {"sample_errors_and_disable", test_sample_errors_and_disable},
    {"busy_entire_pattern_and_sleep", test_busy_entire_pattern_and_sleep},
    {"shutdown_does_not_wait", test_shutdown_does_not_wait},
    {"warning_busy_and_reordered", test_warning_busy_and_reordered},
};

int main(void) {
    size_t count = sizeof(k_tests) / sizeof(k_tests[0]);
    int failed_tests = 0;

    printf("Running %zu host FSM tests\n", count);
    for (size_t i = 0; i < count; ++i) {
        int before = s_failures;
        s_current_test = k_tests[i].name;
        printf("[ RUN  ] %s\n", s_current_test);
        k_tests[i].fn();
        if (s_failures == before) {
            printf("[ PASS ] %s\n", s_current_test);
        } else {
            printf("[ FAIL ] %s\n", s_current_test);
            ++failed_tests;
        }
    }

    printf("\n%zu tests, %d failed, %d check failures\n", count, failed_tests,
           s_failures);
    return failed_tests == 0 ? 0 : 1;
}
