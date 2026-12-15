#ifndef CHARGING_MONITOR_H
#define CHARGING_MONITOR_H

#include "runtime_events.h"

typedef enum {
    CHARGING_MONITOR_IDLE = 0,
    CHARGING_MONITOR_CONFIRMING,
    CHARGING_MONITOR_CHARGING,
    CHARGING_MONITOR_FINISHING,
} charging_monitor_state_t;

typedef struct {
    charging_monitor_state_t state;
    int64_t finishing_since_us;
    int64_t last_sample_us;
} charging_monitor_t;

/* Only correlated periodic results and scheduler ticks are inputs.
 * Return at most one transition event for synchronous dispatch. */
runtime_event_kind_t charging_monitor_step(charging_monitor_t *monitor,
                                         const runtime_event_t *event,
                                         int64_t now_us);

#endif
