#include "charging_monitor.h"

#include <math.h>

#define FINISH_CONFIRM_US 5000000LL
/* Active sampling is 1 Hz with a 1.5 s request timeout. */
#define SAMPLE_STALE_US 3000000LL

static runtime_event_kind_t fail(charging_monitor_t *monitor) {
    *monitor = (charging_monitor_t){0};
    return RTEVT_CHARGING_DETECTION_FAILED;
}

runtime_event_kind_t charging_monitor_step(charging_monitor_t *monitor,
                                         const runtime_event_t *event,
                                         int64_t now_us) {
    if (event->kind == RTEVT_DEADLINE_CHECK) {
        if (monitor->state != CHARGING_MONITOR_IDLE &&
            now_us - monitor->last_sample_us >= SAMPLE_STALE_US) {
            return fail(monitor);
        }
        return RTEVT_NONE;
    }
    if (event->context != MEASURE_PERIODIC) return RTEVT_NONE;
    if (event->kind == RTEVT_INA_SAMPLE_FAILED ||
        event->kind == RTEVT_MEASURE_TIMEOUT) return fail(monitor);
    if (event->kind != RTEVT_INA_SAMPLE_OK) return RTEVT_NONE;

    int64_t sample_us = event->monotonic_timestamp_us > 0
                        ? event->monotonic_timestamp_us : now_us;
    if (monitor->state != CHARGING_MONITOR_IDLE &&
        sample_us <= monitor->last_sample_us) return RTEVT_NONE;
    if (!isfinite(event->current_ma) || now_us - sample_us >= SAMPLE_STALE_US ||
        (monitor->state != CHARGING_MONITOR_IDLE &&
         sample_us - monitor->last_sample_us >= SAMPLE_STALE_US)) {
        return fail(monitor);
    }
    monitor->last_sample_us = sample_us;
    bool negative = event->current_ma < 0.0f;
    switch (monitor->state) {
        case CHARGING_MONITOR_IDLE:
            if (negative) monitor->state = CHARGING_MONITOR_CONFIRMING;
            break;
        case CHARGING_MONITOR_CONFIRMING:
            monitor->state = negative ? CHARGING_MONITOR_CHARGING
                                      : CHARGING_MONITOR_IDLE;
            if (negative) return RTEVT_CHARGING_STARTED;
            break;
        case CHARGING_MONITOR_CHARGING:
            if (!negative) {
                monitor->state = CHARGING_MONITOR_FINISHING;
                monitor->finishing_since_us = sample_us;
            }
            break;
        case CHARGING_MONITOR_FINISHING:
            if (negative) {
                monitor->state = CHARGING_MONITOR_CHARGING;
            } else if (sample_us - monitor->finishing_since_us >= FINISH_CONFIRM_US) {
                monitor->state = CHARGING_MONITOR_IDLE;
                return RTEVT_CHARGING_FINISHED;
            }
            break;
    }
    return RTEVT_NONE;
}
