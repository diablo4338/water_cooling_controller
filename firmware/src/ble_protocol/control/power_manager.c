#include "power_manager.h"

const char *power_manager_block_reason_name(power_sleep_block_reason_t reason) {
    switch (reason) {
        case POWER_SLEEP_ALLOWED: return "allowed";
        case POWER_BLOCK_WORKING: return "working";
        case POWER_BLOCK_BLE: return "ble_active";
        case POWER_BLOCK_LOAD_TRANSITION: return "load_transition";
        case POWER_BLOCK_LOAD_ERROR: return "load_error";
        case POWER_BLOCK_BUZZER: return "buzzer_active";
        case POWER_BLOCK_ACTION: return "action_pending";
        case POWER_BLOCK_EVENT: return "event_pending";
        case POWER_BLOCK_CRITICAL: return "critical_pending";
        case POWER_BLOCK_NEED_CHARGING: return "need_charging";
        case POWER_BLOCK_CHARGING_DETECTION: return "charging_detection";
        case POWER_BLOCK_REED_DETECTOR: return "reed_detection";
        default: return "unknown";
    }
}

power_sleep_block_reason_t power_manager_sleep_block_reason(
    const power_snapshot_t *snapshot) {
    if (!snapshot) return POWER_BLOCK_CRITICAL;
    if (snapshot->ble_state != BLE_FSM_OFF) {
        return POWER_BLOCK_BLE;
    }
    if (snapshot->load_state == LOAD_FSM_STARTING ||
        snapshot->load_state == LOAD_FSM_STOPPING) {
        return POWER_BLOCK_LOAD_TRANSITION;
    }
    if (snapshot->load_state == LOAD_FSM_ERROR) return POWER_BLOCK_LOAD_ERROR;
    if (snapshot->load_state == LOAD_FSM_NEED_CHARGING &&
        !snapshot->charging_sleepable) {
        return POWER_BLOCK_NEED_CHARGING;
    }
    if (snapshot->charging_detection_pending) return POWER_BLOCK_CHARGING_DETECTION;
    if (snapshot->reed_detection_pending) return POWER_BLOCK_REED_DETECTOR;
    if (snapshot->buzzer_state != BUZZER_FSM_IDLE) return POWER_BLOCK_BUZZER;
    if (snapshot->action_pending) return POWER_BLOCK_ACTION;
    if (snapshot->event_pending) return POWER_BLOCK_EVENT;
    if (snapshot->critical_pending) return POWER_BLOCK_CRITICAL;
    if (snapshot->prevent_sleep_while_working && snapshot->load_state == LOAD_FSM_WORKING)
        return POWER_BLOCK_WORKING;
    return POWER_SLEEP_ALLOWED;
}

bool power_manager_can_sleep(const power_snapshot_t *snapshot) {
    return power_manager_sleep_block_reason(snapshot) == POWER_SLEEP_ALLOWED;
}

int64_t power_manager_next_wake(const load_fsm_t *load, int64_t now_us,
                                int64_t normal_wake_us) {
    int64_t wake_us = normal_wake_us;
    if (load && load->state == LOAD_FSM_NEED_CHARGING) {
        if (load->charging_deadline_us < wake_us)
            wake_us = load->charging_deadline_us;
        if (load->charging_end_us < wake_us)
            wake_us = load->charging_end_us;
    }
    return wake_us < now_us ? now_us : wake_us;
}
