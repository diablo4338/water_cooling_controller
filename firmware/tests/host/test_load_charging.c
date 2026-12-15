#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "load_fsm.h"
#include "power_manager.h"

static const load_fsm_config_t config = {
    .low_current_ma = 100.0f,
    .low_voltage_v = 6.6f,
    .low_current_timeout_us = 0,
    .need_charging_confirm_us = 5000000,
    .measure_timeout_us = 1500000,
    .charging_blink_interval_ms = 1000,
};

static runtime_command_list_t step(load_fsm_t *fsm, runtime_event_t event,
                                   int64_t now_us) {
    runtime_command_list_t commands;
    runtime_command_list_init(&commands);
    event.timestamp_us = now_us;
    load_fsm_step(fsm, &event, &config, now_us, &commands);
    return commands;
}

static runtime_event_t event(runtime_event_kind_t kind, int64_t now_us) {
    return runtime_event_make(kind, now_us);
}

static runtime_event_t sample(runtime_event_kind_t kind,
                              measure_context_t context, uint32_t request_id,
                              float voltage_v, float current_ma,
                              int64_t now_us) {
    runtime_event_t result = event(kind, now_us);
    result.context = context;
    result.request_id = request_id;
    result.voltage_v = voltage_v;
    result.current_ma = current_ma;
    return result;
}

static runtime_command_t find_command(const runtime_command_list_t *commands,
                                      runtime_command_kind_t kind) {
    for (uint8_t i = 0; i < commands->count; ++i) {
        if (commands->items[i].kind == kind) return commands->items[i];
    }
    assert(!"expected command missing");
    return (runtime_command_t){0};
}

static int count_command(const runtime_command_list_t *commands,
                         runtime_command_kind_t kind) {
    int count = 0;
    for (uint8_t i = 0; i < commands->count; ++i) {
        if (commands->items[i].kind == kind) ++count;
    }
    return count;
}

static void qualify_need_charging(load_fsm_t *fsm) {
    load_fsm_init(fsm, true, false, 0);
    (void)step(fsm, event(RTEVT_WHEEL_STOP_CONFIRMED, 1), 1);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC, 1,
                                 6.0f, 50.0f, 1000000);
    runtime_command_list_t commands = step(fsm, low, 1000000);
    assert(fsm->state == LOAD_FSM_WORKING);
    assert(fsm->low_voltage_current_pending);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);

    low.request_id = 2;
    low.timestamp_us = 6000000;
    commands = step(fsm, low, 6000000);
    assert(fsm->state == LOAD_FSM_NEED_CHARGING);
    assert(fsm->charging_phase == LOAD_CHARGE_TURNING_ON);
    assert(!fsm->low_current_pending);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_ON) == 1);
    assert(commands.count == 1);
}

static void acknowledge(load_fsm_t *fsm, bool on, uint32_t operation_id,
                       int64_t now_us) {
    runtime_event_t ack = event(RTEVT_LOAD_GPIO_APPLIED, now_us);
    ack.operation_id = operation_id;
    ack.bool_value = on;
    (void)step(fsm, ack, now_us);
}

static runtime_command_t request_charge_measurement(load_fsm_t *fsm,
                                                    int64_t now_us) {
    runtime_event_t deadline = event(RTEVT_DEADLINE_CHECK, now_us);
    runtime_command_list_t commands = step(fsm, deadline, now_us);
    assert(fsm->charging_phase == LOAD_CHARGE_MEASURING);
    assert(count_command(&commands, RCMD_START_MEASURE_TIMEOUT) == 1);
    assert(count_command(&commands, RCMD_INA_REQUEST) == 1);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);
    return find_command(&commands, RCMD_INA_REQUEST);
}

static void test_confirmation_and_timer_reset_conditions(void) {
    load_fsm_t fsm;
    load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC, 1,
                                 6.0f, 50.0f, 1000000);
    (void)step(&fsm, low, 1000000);
    low.timestamp_us = 5900000;
    (void)step(&fsm, low, 5900000);
    assert(fsm.state == LOAD_FSM_WORKING);

    low.timestamp_us = 6000000;
    low.voltage_v = 6.7f;
    (void)step(&fsm, low, 6000000);
    assert(!fsm.low_voltage_current_pending);
    low.timestamp_us = 7000000;
    low.voltage_v = 6.0f;
    low.current_ma = 50.0f;
    (void)step(&fsm, low, 7000000);
    runtime_event_t failed =
        sample(RTEVT_INA_SAMPLE_FAILED, MEASURE_PERIODIC, 3, NAN, NAN, 8000000);
    (void)step(&fsm, failed, 8000000);
    assert(!fsm.low_voltage_current_pending);
    low.timestamp_us = 13000000;
    (void)step(&fsm, low, 13000000);
    assert(fsm.state == LOAD_FSM_WORKING);
    low.timestamp_us = 18000000;
    low.current_ma = 150.0f;
    (void)step(&fsm, low, 18000000);
    assert(!fsm.low_voltage_current_pending);
    assert(fsm.state == LOAD_FSM_WORKING);
}

static void test_low_measurement_precedes_off_and_repeated_cycle(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    uint32_t first_on = fsm.operation_id;
    acknowledge(&fsm, true, first_on, 6000000);
    assert(fsm.output_on && fsm.charging_phase == LOAD_CHARGE_ON);

    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_NEED_CHARGING,
                                 request.request_id, 6.0f, 50.0f, 7000001);
    runtime_command_list_t commands = step(&fsm, low, 7000001);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    assert(fsm.charging_phase == LOAD_CHARGE_TURNING_OFF);
    runtime_command_t off =
        find_command(&commands, RCMD_LOAD_OUTPUT_OFF);
    assert(off.operation_id == fsm.operation_id);

    acknowledge(&fsm, false, off.operation_id, 7000002);
    assert(!fsm.output_on && fsm.charging_phase == LOAD_CHARGE_OFF);
    runtime_event_t deadline = event(RTEVT_DEADLINE_CHECK, 8000002);
    commands = step(&fsm, deadline, 8000002);
    runtime_command_t next_on =
        find_command(&commands, RCMD_LOAD_OUTPUT_ON);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    acknowledge(&fsm, true, next_on.operation_id, 8000003);
    request = request_charge_measurement(&fsm, 9000003);
    runtime_event_t high = sample(RTEVT_INA_SAMPLE_OK, MEASURE_NEED_CHARGING,
                                  request.request_id, 5.5f, 125.0f, 9000004);
    commands = step(&fsm, high, 9000004);
    assert(fsm.state == LOAD_FSM_WORKING);
    assert(fsm.output_on);
    assert(!fsm.low_current_pending && !fsm.low_voltage_current_pending);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);

    runtime_event_t stale_timeout = event(RTEVT_MEASURE_TIMEOUT, 9500000);
    stale_timeout.context = MEASURE_NEED_CHARGING;
    stale_timeout.request_id = request.request_id;
    commands = step(&fsm, stale_timeout, 9500000);
    assert(fsm.state == LOAD_FSM_WORKING && fsm.output_on);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);

    low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC, 9,
                 6.0f, 50.0f, 10000000);
    (void)step(&fsm, low, 10000000);
    low.timestamp_us = 15000000;
    commands = step(&fsm, low, 15000000);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_ON) == 1);
}

static void test_invalid_and_failed_measurements_never_turn_off(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    uint32_t on_id = fsm.operation_id;
    acknowledge(&fsm, true, on_id, 6000000);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);

    runtime_event_t invalid = sample(RTEVT_INA_SAMPLE_OK,
                                     MEASURE_NEED_CHARGING,
                                     request.request_id, NAN, 20.0f, 7000001);
    runtime_command_list_t commands = step(&fsm, invalid, 7000001);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING && fsm.output_on);
    assert(fsm.charging_phase == LOAD_CHARGE_RETRY_MEASUREMENT);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);

    runtime_event_t deadline = event(RTEVT_DEADLINE_CHECK, 8000001);
    commands = step(&fsm, deadline, 8000001);
    runtime_command_t retry = find_command(&commands, RCMD_INA_REQUEST);
    assert(retry.request_id != request.request_id);
    assert(fsm.output_on && fsm.state == LOAD_FSM_NEED_CHARGING);
    runtime_event_t failed = sample(RTEVT_INA_SAMPLE_FAILED,
                                    MEASURE_NEED_CHARGING,
                                    retry.request_id, NAN, NAN, 8000002);
    commands = step(&fsm, failed, 8000002);
    assert(fsm.charging_phase == LOAD_CHARGE_RETRY_MEASUREMENT);
    assert(fsm.output_on);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);
}

static void test_threshold_equality_does_not_recover(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    acknowledge(&fsm, true, fsm.operation_id, 6000000);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t equal = sample(RTEVT_INA_SAMPLE_OK,
                                   MEASURE_NEED_CHARGING, request.request_id,
                                   6.0f, config.low_current_ma, 7000001);
    runtime_command_list_t commands = step(&fsm, equal, 7000001);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    assert(fsm.charging_phase == LOAD_CHARGE_TURNING_OFF);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 1);
}

static void test_timeout_and_failure_retry_without_off(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    acknowledge(&fsm, true, fsm.operation_id, 6000000);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t timeout = event(RTEVT_MEASURE_TIMEOUT, 8500000);
    timeout.context = MEASURE_NEED_CHARGING;
    timeout.request_id = request.request_id;
    runtime_command_list_t commands = step(&fsm, timeout, 8500000);
    assert(fsm.output_on && fsm.state == LOAD_FSM_NEED_CHARGING);
    assert(fsm.charging_phase == LOAD_CHARGE_RETRY_MEASUREMENT);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);
    runtime_event_t fail = sample(RTEVT_INA_SAMPLE_FAILED,
                                  MEASURE_NEED_CHARGING,
                                  request.request_id, NAN, NAN, 8500001);
    (void)step(&fsm, fail, 8500001);
    assert(fsm.charging_phase == LOAD_CHARGE_RETRY_MEASUREMENT);
    assert(fsm.output_on);
}

static void test_measurement_timeout_setup_failure_is_bounded(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    acknowledge(&fsm, true, fsm.operation_id, 6000000);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);

    runtime_event_t failed = event(RTEVT_ACTION_FAILED, 7000001);
    failed.operation_id = fsm.operation_id;
    failed.command_kind = RCMD_START_MEASURE_TIMEOUT;
    failed.context = MEASURE_NEED_CHARGING;
    failed.request_id = request.request_id;
    runtime_command_list_t commands = step(&fsm, failed, 7000001);
    assert(fsm.charging_phase == LOAD_CHARGE_RETRY_MEASUREMENT);
    assert(fsm.output_on);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);
}

static void test_stale_ack_gpio_failure_and_sleep_block(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    uint32_t first_on = fsm.operation_id;
    runtime_event_t stale = event(RTEVT_LOAD_GPIO_APPLIED, 6000000);
    stale.operation_id = first_on + 1U;
    stale.bool_value = false;
    (void)step(&fsm, stale, 6000000);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING && fsm.output_on);

    acknowledge(&fsm, true, first_on, 6000000);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_NEED_CHARGING,
                                 request.request_id, 6.0f, 50.0f, 7000001);
    runtime_command_list_t commands = step(&fsm, low, 7000001);
    runtime_command_t off = find_command(&commands, RCMD_LOAD_OUTPUT_OFF);
    for (int i = 0; i < 4; ++i) {
        runtime_event_t failed = event(RTEVT_LOAD_GPIO_FAILED, 7000002 + i);
        failed.operation_id = off.operation_id;
        failed.bool_value = false;
        commands = step(&fsm, failed, 7000002 + i);
    }
    assert(fsm.state == LOAD_FSM_ERROR);
    assert(fsm.output_on);

    power_snapshot_t snapshot = {0};
    snapshot.ble_state = BLE_FSM_OFF;
    snapshot.load_state = LOAD_FSM_ERROR;
    assert(power_manager_sleep_block_reason(&snapshot) == POWER_BLOCK_LOAD_ERROR);
    snapshot.load_state = LOAD_FSM_NEED_CHARGING;
    snapshot.buzzer_state = BUZZER_FSM_IDLE;
    assert(power_manager_sleep_block_reason(&snapshot) ==
           POWER_BLOCK_NEED_CHARGING);
}

static void test_gpio_off_failure_restores_on(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    uint32_t on_id = fsm.operation_id;
    acknowledge(&fsm, true, on_id, 6000000);

    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK,
                                 MEASURE_NEED_CHARGING, request.request_id,
                                 6.0f, 50.0f, 7000001);
    runtime_command_list_t commands = step(&fsm, low, 7000001);
    runtime_command_t off = find_command(&commands, RCMD_LOAD_OUTPUT_OFF);
    uint32_t off_id = off.operation_id;

    runtime_event_t failed = event(RTEVT_LOAD_GPIO_FAILED, 7000002);
    failed.operation_id = off_id;
    failed.bool_value = false;
    commands = step(&fsm, failed, 7000002);
    assert(fsm.state == LOAD_FSM_ERROR && commands.count == 1);
    runtime_command_t retry = find_command(&commands, RCMD_LOAD_OUTPUT_RESTORE_ON);
    assert(retry.bool_value && retry.operation_id != off_id);
    acknowledge(&fsm, false, off_id, 7000003);
    assert(fsm.state == LOAD_FSM_ERROR);
    acknowledge(&fsm, true, retry.operation_id, 7000004);
    assert(fsm.state == LOAD_FSM_WORKING && fsm.output_on);
}

static void test_confirmation_survives_short_sleep_cycles(void) {
    load_fsm_t fsm;
    load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
    for (int cycle = 0; cycle <= 5; ++cycle) {
        int64_t now = 1000000LL + cycle * 1200000LL;
        runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC,
                                     cycle + 1, 2.14f, 0.5f, now);
        (void)step(&fsm, low, now);
        if (cycle < 5) {
            assert(fsm.state == LOAD_FSM_WORKING);
            bool pending = fsm.low_voltage_current_pending;
            int64_t since = fsm.low_voltage_current_since_us;
            /* Each wake constructs a fresh FSM, just like the runtime. */
            load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
            load_fsm_restore_charging_confirmation(&fsm, pending, since);
            assert(fsm.low_voltage_current_pending);
            assert(fsm.low_voltage_current_since_us == 1000000);
        }
    }
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);

    load_fsm_init(&fsm, false, false, 0);
    load_fsm_restore_charging_confirmation(&fsm, true, 1000000);
    assert(!fsm.low_voltage_current_pending);

    load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
    load_fsm_restore_charging_confirmation(&fsm, true, 1000000);
    runtime_event_t failed = sample(RTEVT_INA_SAMPLE_FAILED, MEASURE_PERIODIC,
                                    10, NAN, NAN, 7000000);
    (void)step(&fsm, failed, 7000000);
    assert(!fsm.low_voltage_current_pending);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC,
                                 11, 2.14f, 0.5f, 8000000);
    (void)step(&fsm, low, 8000000);
    assert(fsm.state == LOAD_FSM_WORKING);
    assert(fsm.low_voltage_current_since_us == 8000000);
}

static void test_configured_low_voltage_threshold(void) {
    load_fsm_t fsm;
    load_fsm_config_t policy = config;
    policy.low_voltage_v = 7.0f;
    load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
    runtime_command_list_t commands;
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC,
                                 1, 6.8f, 0.5f, 1000000);
    runtime_command_list_init(&commands);
    load_fsm_step(&fsm, &low, &policy, 1000000, &commands);
    assert(fsm.low_voltage_current_pending);
    low.timestamp_us = 6000000;
    load_fsm_step(&fsm, &low, &policy, 6000000, &commands);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);

    load_fsm_init(&fsm, true, false, 0);
    fsm.wheel_stopped = true;
    low.voltage_v = 7.0f;
    runtime_command_list_init(&commands);
    load_fsm_step(&fsm, &low, &policy, 6000000, &commands);
    assert(!fsm.low_voltage_current_pending);
    policy.low_voltage_v = 0;
    low.voltage_v = 0;
    load_fsm_step(&fsm, &low, &policy, 6000000, &commands);
    assert(!fsm.low_voltage_current_pending);
}

static void test_voltage_recovery_uses_updated_threshold(void) {
    const float thresholds[] = {5.5f, 6.0f, 0.0f};
    for (unsigned i = 0; i < sizeof(thresholds) / sizeof(thresholds[0]); ++i) {
        load_fsm_t fsm;
        qualify_need_charging(&fsm);
        acknowledge(&fsm, true, fsm.operation_id, 6000000);
        runtime_command_t request = request_charge_measurement(&fsm, 7000000);
        load_fsm_config_t updated = config;
        updated.low_voltage_v = thresholds[i];
        runtime_event_t fresh = sample(RTEVT_INA_SAMPLE_OK,
                                       MEASURE_NEED_CHARGING, request.request_id,
                                       6.0f, 0.5f, 7000001);
        runtime_command_list_t commands;
        runtime_command_list_init(&commands);
        load_fsm_step(&fsm, &fresh, &updated, 7000001, &commands);
        assert(fsm.state == LOAD_FSM_WORKING);
        assert(fsm.output_on);
        assert(fsm.charging_phase == LOAD_CHARGE_NONE);
        assert(!fsm.low_voltage_current_pending);
        assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 0);
    }
}

static void test_periodic_voltage_cannot_recover_charging(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    acknowledge(&fsm, true, fsm.operation_id, 6000000);
    runtime_event_t periodic = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC,
                                      99, 8.4f, 0.5f, 6500000);
    (void)step(&fsm, periodic, 6500000);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    runtime_event_t stale = sample(RTEVT_INA_SAMPLE_OK, MEASURE_NEED_CHARGING,
                                   request.request_id + 1, 8.4f, 0.5f, 7000001);
    (void)step(&fsm, stale, 7000001);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    stale.request_id = request.request_id;
    stale.timestamp_us = 7000002;
    (void)step(&fsm, stale, 7000002);
    assert(fsm.state == LOAD_FSM_WORKING && fsm.output_on);
}

static void test_stop_required_and_no_idle_entry(void) {
    load_fsm_t fsm;
    load_fsm_init(&fsm, true, false, 0);
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_PERIODIC, 1,
                                 6.0f, 50.0f, 1000000);
    (void)step(&fsm, low, 1000000);
    (void)step(&fsm, low, 6000000);
    assert(fsm.state == LOAD_FSM_WORKING);
    (void)step(&fsm, event(RTEVT_WHEEL_STOP_CONFIRMED, 6000001), 6000001);
    (void)step(&fsm, low, 6000002);
    assert(fsm.state == LOAD_FSM_NEED_CHARGING);
    load_fsm_init(&fsm, false, false, 0);
    (void)step(&fsm, event(RTEVT_WHEEL_STOP_CONFIRMED, 1), 1);
    (void)step(&fsm, low, 1000000);
    (void)step(&fsm, low, 9000000);
    assert(fsm.state == LOAD_FSM_IDLE);
}

static void test_sleep_restore_deadlines_and_ble_policy(void) {
    load_fsm_t fsm;
    qualify_need_charging(&fsm);
    acknowledge(&fsm, true, fsm.operation_id, 6000000);
    assert(load_fsm_charging_sleepable(&fsm));
    int64_t end = fsm.charging_end_us;
    assert(end == 606000000);
    assert(power_manager_next_wake(&fsm, 6000000, 16000000) == 7000000);
    assert(power_manager_next_wake(&fsm, 6000000, 6500000) == 6500000);
    load_fsm_restore_charging(&fsm, true, 7000000, end);
    assert(load_fsm_charging_sleepable(&fsm));
    runtime_command_t request = request_charge_measurement(&fsm, 7000000);
    assert(!load_fsm_charging_sleepable(&fsm));
    runtime_event_t low = sample(RTEVT_INA_SAMPLE_OK, MEASURE_NEED_CHARGING,
                                 request.request_id, 6, 50, 7000001);
    (void)step(&fsm, low, 7000001);
    acknowledge(&fsm, false, fsm.operation_id, 7000002);
    assert(load_fsm_charging_sleepable(&fsm));
    load_fsm_restore_charging(&fsm, false, 8000002, end);
    assert(!fsm.output_on && fsm.charging_end_us == end);
    power_snapshot_t snapshot = { .ble_state = BLE_FSM_OFF,
        .load_state = LOAD_FSM_NEED_CHARGING,
        .buzzer_state = BUZZER_FSM_IDLE, .charging_sleepable = true };
    assert(power_manager_can_sleep(&snapshot));
    snapshot.ble_state = BLE_FSM_CONNECTED;
    assert(power_manager_sleep_block_reason(&snapshot) == POWER_BLOCK_BLE);
    snapshot.ble_state = BLE_FSM_ADVERTISING;
    assert(power_manager_sleep_block_reason(&snapshot) == POWER_BLOCK_BLE);
    fsm.charging_deadline_us = end;
    assert(power_manager_next_wake(&fsm, end, end + 10000000) == end);
    runtime_command_list_t commands = step(&fsm, event(RTEVT_DEADLINE_CHECK, end), end);
    assert(fsm.state == LOAD_FSM_STOPPING);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_OFF) == 1);
    assert(count_command(&commands, RCMD_LOAD_OUTPUT_ON) == 0);
    assert(commands.count == 1);
    acknowledge(&fsm, false, fsm.operation_id, end + 1);
    assert(fsm.state == LOAD_FSM_IDLE);
}

static void test_motion_recovers_all_blink_phases(void) {
    const load_charging_phase_t phases[] = { LOAD_CHARGE_ON, LOAD_CHARGE_OFF,
        LOAD_CHARGE_TURNING_OFF, LOAD_CHARGE_TURNING_ON, LOAD_CHARGE_MEASURING };
    for (unsigned i = 0; i < sizeof(phases) / sizeof(phases[0]); ++i) {
        load_fsm_t fsm;
        load_fsm_restore_charging(&fsm, phases[i] != LOAD_CHARGE_OFF &&
                                  phases[i] != LOAD_CHARGE_TURNING_ON,
                                  7000000, 606000000);
        fsm.charging_phase = phases[i];
        (void)step(&fsm, event(RTEVT_WHEEL_MOTION_CONFIRMED, 6500000), 6500000);
        if (phases[i] == LOAD_CHARGE_TURNING_OFF) {
            acknowledge(&fsm, false, fsm.operation_id, 6500001);
        }
        if (fsm.state == LOAD_FSM_NEED_CHARGING) {
            assert(fsm.charging_phase == LOAD_CHARGE_TURNING_ON);
            acknowledge(&fsm, true, fsm.operation_id, 6500002);
        }
        assert(fsm.state == LOAD_FSM_WORKING && fsm.output_on);
        assert(!fsm.wheel_stopped);
    }
}

static void test_persistent_restore_failure(void) {
    load_fsm_t fsm;
    load_fsm_restore_charging(&fsm, false, 1, 2);
    runtime_event_t failure = event(RTEVT_LOAD_RESTORE_FAILED, 3);
    runtime_command_list_t commands = step(&fsm, failure, 3);
    assert(!commands.count && fsm.state == LOAD_FSM_ERROR);
    for (unsigned i = 0; i < 32; ++i) {
        int64_t due = fsm.action_deadline_us;
        assert(due > 0);
        runtime_event_t tick = event(RTEVT_DEADLINE_CHECK, due);
        assert(!step(&fsm, tick, due - 1).count);
        tick.bool_value = true;
        assert(!step(&fsm, tick, due).count);
        tick.bool_value = false;
        commands = step(&fsm, tick, due);
        assert(commands.count == 1 && commands.items[0].kind == RCMD_LOAD_OUTPUT_RESTORE_ON);
        assert(commands.items[0].bool_value && fsm.action_deadline_us == due + 1000000);
        if (i % 3 == 0) continue; /* lost ACK */
        failure = event(i % 3 == 1 ? RTEVT_ACTION_FAILED : RTEVT_LOAD_GPIO_FAILED, due);
        failure.command_kind = RCMD_LOAD_OUTPUT_RESTORE_ON;
        failure.operation_id = fsm.operation_id;
        failure.bool_value = true;
        assert(!step(&fsm, failure, due).count && fsm.state == LOAD_FSM_ERROR);
    }
}

int main(void) {
    test_persistent_restore_failure();
    test_stop_required_and_no_idle_entry();
    test_sleep_restore_deadlines_and_ble_policy();
    test_motion_recovers_all_blink_phases();
    test_voltage_recovery_uses_updated_threshold();
    test_periodic_voltage_cannot_recover_charging();
    test_configured_low_voltage_threshold();
    test_confirmation_survives_short_sleep_cycles();
    test_confirmation_and_timer_reset_conditions();
    test_low_measurement_precedes_off_and_repeated_cycle();
    test_invalid_and_failed_measurements_never_turn_off();
    test_threshold_equality_does_not_recover();
    test_timeout_and_failure_retry_without_off();
    test_measurement_timeout_setup_failure_is_bounded();
    test_stale_ack_gpio_failure_and_sleep_block();
    test_gpio_off_failure_restores_on();
    puts("load charging FSM tests passed");
    return 0;
}
