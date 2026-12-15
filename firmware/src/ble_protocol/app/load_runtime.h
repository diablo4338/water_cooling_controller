#ifndef LOAD_RUNTIME_H
#define LOAD_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_system.h"
#include "power_manager.h"
#include "runtime_events.h"

/* Consume the first successful dispatch pass, including a normal resume. */
static inline runtime_event_kind_t runtime_take_boot_event(
    bool *first_pass, esp_reset_reason_t reset, bool valid_rtc) {
    if (!*first_pass) return RTEVT_NONE;
    *first_pass = false;
    if (reset == ESP_RST_POWERON) return RTEVT_POWER_ON;
    if (reset == ESP_RST_DEEPSLEEP && valid_rtc) return RTEVT_NONE;
    return RTEVT_UNRECOGNIZED_REBOOT;
}

typedef struct {
    uint8_t load_state;
    uint8_t button_pressed;
    float temperature_c;
    float voltage_v;
    float current_ma;
} load_runtime_snapshot_t;

/* Restore retained outputs, configure board GPIOs, initialize the event bus,
 * action executor and all three runtime FSMs.  Does not start BLE. */
void load_runtime_init(void);

/* Serialized event dispatcher and scheduler.  Runs forever (or until Deep
 * Sleep is entered by the action executor). */
void load_runtime_task(void *arg);

void load_runtime_get_snapshot(load_runtime_snapshot_t *out);

/* Power Manager inputs, read by the action executor under the dispatch lock. */
void load_runtime_get_power_snapshot(power_snapshot_t *out);

/* Called after an attempted Deep Sleep command returns to the executor. */
void load_runtime_sleep_attempt_finished(void);

/* Enter configured sleep. Returns true after light-sleep wake, false on abort. */
bool load_runtime_prepare_sleep(void);

#endif
