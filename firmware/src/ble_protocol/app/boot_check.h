#pragma once

#include <stdlib.h>

#include "esp_err.h"
#include "esp_log.h"

/* Mandatory startup checks must remain effective with -DNDEBUG. */
static inline void require_boot_ok(esp_err_t result, const char *step) {
    if (result != ESP_OK) {
        ESP_LOGE("runtime", "%s failed: %s", step, esp_err_to_name(result));
        abort();
    }
}
