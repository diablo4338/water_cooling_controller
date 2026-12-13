#pragma once

#include <stdlib.h>

#include "action_executor.h"
#include "esp_log.h"

/* Boot only. Preload the output latch before prepare enables the driver
 * and allocates the phase timer. The owner checks LOW again after prepare. */
static inline void buzzer_init_or_abort(buzzer_fsm_t *owner) {
    if (owner->io || !buzzer_io.level(false) ||
        !buzzer_fsm_init(owner, &buzzer_io)) {
        ESP_LOGE("buzzer", "buzzer initialization failed");
        abort();
    }
}
