#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "charging_monitor.h"

static runtime_event_kind_t sample(charging_monitor_t *m, int64_t us, float ma) {
    runtime_event_t event = runtime_event_make(RTEVT_INA_SAMPLE_OK, 0);
    event.monotonic_timestamp_us = us;
    event.current_ma = ma;
    event.context = MEASURE_PERIODIC;
    return charging_monitor_step(m, &event, us);
}

static void test_confirmation(void) {
    charging_monitor_t m = {0};
    assert(sample(&m, 1, -1) == RTEVT_NONE);
    assert(m.state == CHARGING_MONITOR_CONFIRMING);
    assert(sample(&m, 1000000, 0) == RTEVT_NONE);
    assert(m.state == CHARGING_MONITOR_IDLE);
    assert(sample(&m, 2000000, -1) == RTEVT_NONE);
    assert(sample(&m, 2000000, -1) == RTEVT_NONE);
    runtime_event_t other = runtime_event_make(RTEVT_INA_SAMPLE_FAILED, 0);
    other.context = MEASURE_SHUTDOWN;
    assert(charging_monitor_step(&m, &other, 2500000) == RTEVT_NONE);
    assert(sample(&m, 3000000, -0.1f) == RTEVT_CHARGING_STARTED);
    assert(sample(&m, 4000000, 0) == RTEVT_NONE);
    assert(sample(&m, 6000000, 1) == RTEVT_NONE);
    assert(sample(&m, 8000000, -1) == RTEVT_NONE);
    assert(m.state == CHARGING_MONITOR_CHARGING);
    assert(sample(&m, 9000000, 1) == RTEVT_NONE);
    assert(sample(&m, 11000000, 0) == RTEVT_NONE);
    assert(sample(&m, 13000000, 1) == RTEVT_NONE);
    assert(sample(&m, 13999999, 0) == RTEVT_NONE);
    assert(sample(&m, 14000000, 0) == RTEVT_CHARGING_FINISHED);
    assert(sample(&m, 15000000, 0) == RTEVT_NONE);
}

static void test_failures(void) {
    charging_monitor_t m = {0};
    runtime_event_t tick = runtime_event_make(RTEVT_DEADLINE_CHECK, 0);
    assert(sample(&m, 1, -1) == RTEVT_NONE);
    assert(charging_monitor_step(&m, &tick, 3000001) == RTEVT_CHARGING_DETECTION_FAILED);
    assert(charging_monitor_step(&m, &tick, 4000001) == RTEVT_NONE);
    assert(sample(&m, 5000000, -1) == RTEVT_NONE);
    assert(sample(&m, 6000000, -1) == RTEVT_CHARGING_STARTED);
    assert(sample(&m, 7000000, 0) == RTEVT_NONE);
    assert(sample(&m, 12000000, 0) == RTEVT_CHARGING_DETECTION_FAILED);
    assert(sample(&m, 13000000, -1) == RTEVT_NONE);
    assert(sample(&m, 14000000, NAN) == RTEVT_CHARGING_DETECTION_FAILED);
    assert(m.state == CHARGING_MONITOR_IDLE);
}

int main(void) {
    test_confirmation();
    test_failures();
    puts("charging monitor tests passed");
    return 0;
}
