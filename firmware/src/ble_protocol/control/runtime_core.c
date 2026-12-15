#include "runtime_core.h"

#include <math.h>
#include <string.h>

void runtime_core_init(runtime_core_t *core,
                       const load_fsm_config_t *load_config,
                       const buzzer_fsm_config_t *buzzer_config,
                       const ble_fsm_config_t *ble_config,
                       bool restored_working,
                       bool load_low_pending,
                       int64_t load_low_since_us,
                       bool buzzer_low_pending,
                       bool buzzer_low_alerted,
                       int64_t buzzer_low_since_us) {
    if (!core) return;
    memset(core, 0, sizeof(*core));
    if (load_config) core->load_config = *load_config;
    if (buzzer_config) core->buzzer_config = *buzzer_config;
    if (ble_config) core->ble_config = *ble_config;

    load_fsm_init(&core->load, restored_working, load_low_pending,
                  load_low_since_us);
    if (restored_working) {
        core->warning = (voltage_warning_t) {
            .low_pending = buzzer_low_pending,
            .low_alerted = buzzer_low_alerted,
            .low_since_us = buzzer_low_since_us,
            .threshold_mv = core->buzzer_config.threshold_mv,
        };
    }
    ble_fsm_init(&core->ble, 0);
}

static bool low_voltage(const runtime_core_t *core, float voltage) {
    return core->buzzer_config.threshold_mv && isfinite(voltage) &&
           voltage * 1000.0f < core->buzzer_config.threshold_mv;
}

static void cue(runtime_core_t *core, buzzer_pattern_t pattern, int64_t source_us) {
    buzzer_try_play(&core->buzzer, &core->buzzer_config, pattern, source_us);
}

static void voltage_cue(runtime_core_t *core, float voltage, int64_t source_us) {
    cue(core, low_voltage(core, voltage) ? BUZZER_PATTERN_LOW_BATTERY
                                         : BUZZER_PATTERN_NORMAL, source_us);
}

static void periodic_warning(runtime_core_t *core, const runtime_event_t *event,
                             int64_t source_us) {
    voltage_warning_t *w = &core->warning;
    const buzzer_fsm_config_t *config = &core->buzzer_config;
    if (event->kind != RTEVT_INA_SAMPLE_OK || !low_voltage(core, event->voltage_v)) {
        *w = (voltage_warning_t){0};
    } else if (!w->low_pending || w->threshold_mv != config->threshold_mv ||
               event->timestamp_us < w->low_since_us) {
        *w = (voltage_warning_t){
            .low_pending = true, .low_since_us = event->timestamp_us,
            .threshold_mv = config->threshold_mv,
        };
    } else if (!w->low_alerted && event->timestamp_us - w->low_since_us >
               (int64_t)config->low_delay_s * 1000000LL) {
        w->low_alerted = true; /* Consume the episode even on BUSY. */
        cue(core, BUZZER_PATTERN_WARNING, source_us);
    }
}

static void request_sample(runtime_core_t *core, measure_context_t context,
                           int64_t now_us, runtime_command_list_t *commands) {
    runtime_measurement_t *m = context == MEASURE_STARTUP
                               ? &core->startup : &core->shutdown;
    *m = (runtime_measurement_t){
        .operation_id = core->load.operation_id,
        .request_id = runtime_event_next_id(),
        .deadline_us = now_us + INA_MEASURE_TIMEOUT_US,
    };
    runtime_command_t request = runtime_command_make(RCMD_INA_REQUEST, m->operation_id);
    request.request_id = m->request_id;
    request.context = context;
    if (!runtime_command_list_push(commands, &request)) {
        m->request_id = 0;
        if (context == MEASURE_STARTUP) cue(core, BUZZER_PATTERN_ERROR, now_us);
    }
}

bool runtime_measurement_matches(const runtime_core_t *core,
                                 const runtime_event_t *event, int64_t now_us) {
    if (event->context != MEASURE_STARTUP && event->context != MEASURE_SHUTDOWN)
        return false;
    const runtime_measurement_t *m = event->context == MEASURE_STARTUP
                                     ? &core->startup : &core->shutdown;
    return m->request_id && event->request_id == m->request_id &&
           event->operation_id == m->operation_id && now_us < m->deadline_us;
}

static void handle_sample(runtime_core_t *core, const runtime_event_t *event,
                          int64_t now_us, int64_t source_us) {
    /* The cue originates when the result is produced, before bus delivery. */
    if (!runtime_measurement_matches(core, event, now_us)) return;
    bool startup = event->context == MEASURE_STARTUP;
    runtime_measurement_t *m = startup ? &core->startup : &core->shutdown;
    m->request_id = 0;
    bool valid = event->kind == RTEVT_INA_SAMPLE_OK && isfinite(event->voltage_v);
    if (startup) {
        if (valid) voltage_cue(core, event->voltage_v, source_us);
        else cue(core, BUZZER_PATTERN_ERROR, source_us);
    } else if (valid && low_voltage(core, event->voltage_v)) {
        cue(core, BUZZER_PATTERN_WARNING, source_us);
    }
}

void runtime_core_step(runtime_core_t *core, const runtime_event_t *event,
                       int64_t now_us, runtime_command_list_t *commands) {
    if (!core || !event || !commands) return;
    load_fsm_state_t previous = core->load.state;
    bool was_on = core->load.output_on;
    int64_t source_us = event->monotonic_timestamp_us > 0
                        ? event->monotonic_timestamp_us : now_us;
    load_fsm_step(&core->load, event, &core->load_config,
                  event->timestamp_us > 0 ? event->timestamp_us : now_us, commands);

    if (previous == LOAD_FSM_STARTING && core->load.state == LOAD_FSM_WORKING) {
        request_sample(core, MEASURE_STARTUP, now_us, commands);
    } else if (previous == LOAD_FSM_WORKING && core->load.state == LOAD_FSM_STOPPING) {
        /* Sample under load. Both commands leave this dispatch together.
         * Neither the result nor playback gates the OFF action. */
        uint8_t index = commands->count;
        request_sample(core, MEASURE_SHUTDOWN, now_us, commands);
        if (index && commands->count > index &&
            commands->items[index - 1].kind == RCMD_LOAD_OUTPUT_OFF) {
            runtime_command_t off = commands->items[index - 1];
            commands->items[index - 1] = commands->items[index];
            commands->items[index] = off;
        }
    }

    bool charging = core->load.state == LOAD_FSM_NEED_CHARGING;
    if (!core->load.output_on || charging || core->load.state == LOAD_FSM_STOPPING)
        core->warning = (voltage_warning_t){0};

    if (event->kind == RTEVT_THERMAL_BUTTON_PRESSED && was_on && !charging) {
        voltage_cue(core, event->voltage_v, source_us);
    } else if (event->kind == RTEVT_INA_SAMPLE_OK ||
               event->kind == RTEVT_INA_SAMPLE_FAILED) {
        if (event->context == MEASURE_PERIODIC) {
            if (core->load.state == LOAD_FSM_WORKING)
                periodic_warning(core, event, source_us);
        } else {
            handle_sample(core, event, now_us, source_us);
        }
    } else if (event->kind == RTEVT_ACTION_FAILED &&
               event->command_kind == RCMD_INA_REQUEST) {
        handle_sample(core, event, now_us, source_us);
    } else if (event->kind == RTEVT_DEADLINE_CHECK) {
        buzzer_check_deadline(&core->buzzer);
        if (core->startup.request_id && now_us >= core->startup.deadline_us) {
            core->startup.request_id = 0;
            /* A delayed poll must not replay a timeout that expired while busy. */
            cue(core, BUZZER_PATTERN_ERROR, core->startup.deadline_us);
        }
        if (core->shutdown.request_id && now_us >= core->shutdown.deadline_us)
            core->shutdown.request_id = 0;
    }
    /* Deliver derived events under the same dispatch lock, before sleep
     * evaluation. No queue round trip or callback between FSMs. */
    runtime_event_kind_t transition = charging_monitor_step(
        &core->charging_monitor, event, now_us);
    if (transition != RTEVT_NONE) {
        runtime_event_t notification = runtime_event_make(transition, event->timestamp_us);
        notification.monotonic_timestamp_us = source_us;
        ble_fsm_step(&core->ble, &notification, &core->ble_config, source_us, commands);
    }
    ble_fsm_step(&core->ble, event, &core->ble_config, source_us, commands);
}
