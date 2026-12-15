#ifndef RUNTIME_CORE_H
#define RUNTIME_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "ble_fsm.h"
#include "charging_monitor.h"
#include "buzzer_fsm.h"
#include "load_fsm.h"
#include "runtime_commands.h"
#include "runtime_events.h"

#define INA_MEASURE_TIMEOUT_US 1500000LL

typedef struct {
    uint32_t operation_id;
    uint32_t request_id;
    int64_t deadline_us;
} runtime_measurement_t;

typedef struct {
    bool low_pending;
    bool low_alerted;
    int64_t low_since_us;
    uint16_t threshold_mv;
} voltage_warning_t;

typedef struct {
    load_fsm_t load;
    buzzer_fsm_t buzzer;
    ble_fsm_t ble;
    charging_monitor_t charging_monitor;
    runtime_measurement_t startup;
    runtime_measurement_t shutdown;
    voltage_warning_t warning;

    load_fsm_config_t load_config;
    buzzer_fsm_config_t buzzer_config;
    ble_fsm_config_t ble_config;
} runtime_core_t;

void runtime_core_init(runtime_core_t *core,
                       const load_fsm_config_t *load_config,
                       const buzzer_fsm_config_t *buzzer_config,
                       const ble_fsm_config_t *ble_config,
                       bool restored_working,
                       bool load_low_pending,
                       int64_t load_low_since_us,
                       bool buzzer_low_pending,
                       bool buzzer_low_alerted,
                       int64_t buzzer_low_since_us);

void runtime_core_step(runtime_core_t *core, const runtime_event_t *event,
                       int64_t now_us, runtime_command_list_t *commands);

bool runtime_measurement_matches(const runtime_core_t *core,
                                 const runtime_event_t *event, int64_t now_us);

#endif
