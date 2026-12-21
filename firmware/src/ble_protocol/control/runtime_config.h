#ifndef RUNTIME_CONFIG_H
#define RUNTIME_CONFIG_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define RUNTIME_CONFIG_VALUES_SIZE 37U
#define RUNTIME_CONFIG_WIRE_SIZE (2U + RUNTIME_CONFIG_VALUES_SIZE)
#define RUNTIME_CONFIG_RESULT_SIZE 4U

typedef enum {
    SLEEP_TYPE_DEEP = 0,
    SLEEP_TYPE_LIGHT = 1,
} runtime_sleep_type_t;

typedef struct {
    uint16_t idle_current_ma;
    uint16_t voltage_min_mv;
    uint16_t voltage_max_mv;
    uint32_t idle_timeout_s;
    uint16_t button_delta_deci_c;
    uint16_t tick_ms;
    uint32_t sleep_ms;
    uint8_t prevent_sleep_while_working;
    uint16_t low_voltage_threshold_mv;
    uint16_t buzzer_low_delay_s;
    uint16_t buzzer_button_ms;
    uint16_t buzzer_low_ms;
    uint16_t buzzer_combined_ms;
    uint8_t buzzer_enabled;
    uint16_t charging_blink_interval_ms;
    uint16_t wheel_min_speed_deci_kmh;
    uint16_t wheel_circumference_mm;
    uint8_t sleep_type;
} runtime_config_t;

typedef enum {
    CONFIG_STATUS_OK = 0,
    CONFIG_STATUS_FORMAT = 1,
    CONFIG_STATUS_RANGE = 2,
    CONFIG_STATUS_VOLTAGE_ORDER = 4,
    CONFIG_STATUS_FLASH = 5,
} runtime_config_status_t;

typedef enum {
    CONFIG_FIELD_SLEEP_TYPE = 17,
    CONFIG_FIELD_TICK = 18,
    CONFIG_FIELD_PREVENT_SLEEP = 19,
    CONFIG_FIELD_NONE = 0,
    CONFIG_FIELD_IDLE_CURRENT = 1,
    CONFIG_FIELD_VOLTAGE_MIN = 2,
    CONFIG_FIELD_VOLTAGE_MAX = 3,
    CONFIG_FIELD_IDLE_TIMEOUT = 4,
    CONFIG_FIELD_BUTTON_DELTA = 5,
    CONFIG_FIELD_DEEP_SLEEP = 7,
    CONFIG_FIELD_LOW_VOLTAGE_THRESHOLD = 8,
    CONFIG_FIELD_BUZZER_LOW_DELAY = 9,
    CONFIG_FIELD_BUZZER_BUTTON = 10,
    CONFIG_FIELD_BUZZER_LOW = 11,
    CONFIG_FIELD_BUZZER_COMBINED = 12,
    CONFIG_FIELD_BUZZER_ENABLED = 13,
    CONFIG_FIELD_CHARGING_BLINK_INTERVAL = 14,
    CONFIG_FIELD_WHEEL_MIN_SPEED = 15,
    CONFIG_FIELD_WHEEL_CIRCUMFERENCE = 16,
} runtime_config_field_t;

typedef struct {
    uint16_t request_id;
    runtime_config_status_t status;
    runtime_config_field_t field;
} runtime_config_result_t;

void runtime_config_init(void);
void runtime_config_get(runtime_config_t *out);
/* Clear stored overrides and update the active config only after a successful commit. */
esp_err_t runtime_config_reset_defaults(void);
void runtime_config_encode(uint8_t out[RUNTIME_CONFIG_WIRE_SIZE], uint16_t request_id);
void runtime_config_result_encode(const runtime_config_result_t *result,
                                  uint8_t out[RUNTIME_CONFIG_RESULT_SIZE]);
void runtime_config_apply_wire(const uint8_t *data, size_t length,
                               runtime_config_result_t *result);

#endif
