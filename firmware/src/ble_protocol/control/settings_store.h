#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint8_t id;
    uint32_t value;
} stored_setting_t;

// The caller supplies stable IDs and defaults. Missing IDs keep their defaults.
esp_err_t settings_store_read(stored_setting_t *fields, size_t count);
// Replace known settings together, preserving entries from newer firmware.
esp_err_t settings_store_write(const stored_setting_t *fields, size_t count);
esp_err_t settings_store_reset(void);
