#ifndef POWER_MANAGER_H
#define POWER_MANAGER_H

#include <stdbool.h>

#include "ble_fsm.h"
#include "buzzer_fsm.h"
#include "load_fsm.h"

typedef enum {
    POWER_SLEEP_ALLOWED = 0,
    POWER_BLOCK_WORKING,
    POWER_BLOCK_BLE,
    POWER_BLOCK_LOAD_TRANSITION,
    POWER_BLOCK_LOAD_ERROR,
    POWER_BLOCK_BUZZER,
    POWER_BLOCK_ACTION,
    POWER_BLOCK_EVENT,
    POWER_BLOCK_CRITICAL,
    POWER_BLOCK_NEED_CHARGING,
    POWER_BLOCK_REED_DETECTOR,
    POWER_BLOCK_CHARGING_DETECTION,
} power_sleep_block_reason_t;

typedef struct {
    ble_fsm_state_t ble_state;
    load_fsm_state_t load_state;
    bool prevent_sleep_while_working;
    buzzer_fsm_state_t buzzer_state;
    bool charging_sleepable;
    bool action_pending;
    bool event_pending;
    bool critical_pending;
    bool reed_detection_pending;
    bool charging_detection_pending;
} power_snapshot_t;

power_sleep_block_reason_t power_manager_sleep_block_reason(
    const power_snapshot_t *snapshot);
/* Wall-clock deadlines; return now when overdue work must run before sleep. */
int64_t power_manager_next_wake(const load_fsm_t *load, int64_t now_us,
                                int64_t normal_wake_us);
bool power_manager_can_sleep(const power_snapshot_t *snapshot);
const char *power_manager_block_reason_name(power_sleep_block_reason_t reason);

#endif
