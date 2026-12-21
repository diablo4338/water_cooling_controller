#include "runtime_config.h"

#include <stdbool.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "settings_store.h"

static const char *CONFIG_TAG = "runtime-config";
static portMUX_TYPE config_mux = portMUX_INITIALIZER_UNLOCKED;
static runtime_config_t current_config;

// Permanent field IDs are shared with configuration error reports. Retired
// IDs must never be reused. BLE offsets are independent of this registry.
#define SETTINGS(X) \
    X(IDLE_CURRENT,          idle_current_ma,             100, 0, UINT16_MAX) \
    X(VOLTAGE_MIN,           voltage_min_mv,             6600, 0, UINT16_MAX) \
    X(VOLTAGE_MAX,           voltage_max_mv,             8400, 0, UINT16_MAX) \
    X(IDLE_TIMEOUT,          idle_timeout_s,              300, 0, UINT32_MAX) \
    X(BUTTON_DELTA,          button_delta_deci_c,          20, 0, UINT16_MAX) \
    X(TICK,                  tick_ms,                     250, 250, 1000) \
    X(DEEP_SLEEP,            sleep_ms,                   5000, 0, 86400000) \
    X(PREVENT_SLEEP,         prevent_sleep_while_working,   0, 0, 1) \
    X(LOW_VOLTAGE_THRESHOLD, low_voltage_threshold_mv,    7000, 0, UINT16_MAX) \
    X(BUZZER_LOW_DELAY,      buzzer_low_delay_s,            10, 0, UINT16_MAX) \
    X(BUZZER_BUTTON,         buzzer_button_ms,             500, 0, UINT16_MAX) \
    X(BUZZER_LOW,            buzzer_low_ms,               1000, 0, UINT16_MAX) \
    X(BUZZER_COMBINED,       buzzer_combined_ms,          1500, 0, UINT16_MAX) \
    X(BUZZER_ENABLED,        buzzer_enabled,                 1, 0, 1) \
    X(CHARGING_BLINK_INTERVAL, charging_blink_interval_ms, 200, 200, 60000) \
    X(WHEEL_MIN_SPEED,       wheel_min_speed_deci_kmh,     100, 10, 1200) \
    X(WHEEL_CIRCUMFERENCE,   wheel_circumference_mm,      2220, 900, 10000) \
    X(SLEEP_TYPE,            sleep_type,       SLEEP_TYPE_DEEP, 0, SLEEP_TYPE_LIGHT)

#define DEFAULT_FIELD(id, member, initial, min, max) .member = initial,
static const runtime_config_t default_config = { SETTINGS(DEFAULT_FIELD) };
#undef DEFAULT_FIELD

static bool in_range(uint32_t value, uint32_t min, uint32_t max) {
    return value >= min && value <= max;
}

static uint16_t read_u16(const uint8_t *data) {
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_u32(const uint8_t *data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void write_u16(uint8_t *data, uint16_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

static void write_u32(uint8_t *data, uint32_t value) {
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

/* Only the BLE transport uses positional fields. */
static void encode_values(const runtime_config_t *config,
                          uint8_t out[RUNTIME_CONFIG_VALUES_SIZE]) {
    write_u16(out + 0, config->idle_current_ma);
    write_u16(out + 2, config->voltage_min_mv);
    write_u16(out + 4, config->voltage_max_mv);
    write_u32(out + 6, config->idle_timeout_s);
    write_u16(out + 10, config->button_delta_deci_c);
    write_u16(out + 12, config->tick_ms);
    write_u16(out + 14, config->low_voltage_threshold_mv);
    write_u16(out + 16, config->buzzer_low_delay_s);
    write_u16(out + 18, config->buzzer_button_ms);
    write_u16(out + 20, config->buzzer_low_ms);
    write_u16(out + 22, config->buzzer_combined_ms);
    out[24] = config->buzzer_enabled;
    write_u16(out + 25, config->charging_blink_interval_ms);
    write_u16(out + 27, config->wheel_min_speed_deci_kmh);
    write_u16(out + 29, config->wheel_circumference_mm);
    out[31] = config->sleep_type;
    write_u32(out + 32, config->sleep_ms);
    out[36] = config->prevent_sleep_while_working;
}

static void decode_values(const uint8_t data[RUNTIME_CONFIG_VALUES_SIZE],
                          runtime_config_t *config) {
    *config = (runtime_config_t) {
        .sleep_type = data[31],
        .idle_current_ma = read_u16(data + 0),
        .voltage_min_mv = read_u16(data + 2),
        .voltage_max_mv = read_u16(data + 4),
        .idle_timeout_s = read_u32(data + 6),
        .button_delta_deci_c = read_u16(data + 10),
        .tick_ms = read_u16(data + 12),
        .sleep_ms = read_u32(data + 32),
        .prevent_sleep_while_working = data[36],
        .low_voltage_threshold_mv = read_u16(data + 14),
        .buzzer_low_delay_s = read_u16(data + 16),
        .buzzer_button_ms = read_u16(data + 18),
        .buzzer_low_ms = read_u16(data + 20),
        .buzzer_combined_ms = read_u16(data + 22),
        .buzzer_enabled = data[24],
        .charging_blink_interval_ms = read_u16(data + 25),
        .wheel_min_speed_deci_kmh = read_u16(data + 27),
        .wheel_circumference_mm = read_u16(data + 29),
    };
}

static runtime_config_status_t validate_config(const runtime_config_t *config,
                                               runtime_config_field_t *field) {
    *field = CONFIG_FIELD_NONE;
#define CHECK_FIELD(id, member, initial, min, max) \
    if (!in_range(config->member, min, max)) { \
        *field = CONFIG_FIELD_##id; \
        return CONFIG_STATUS_RANGE; \
    }
    SETTINGS(CHECK_FIELD)
#undef CHECK_FIELD
    if (config->voltage_max_mv <= config->voltage_min_mv) {
        *field = CONFIG_FIELD_VOLTAGE_MAX;
        return CONFIG_STATUS_VOLTAGE_ORDER;
    }
    return CONFIG_STATUS_OK;
}

void runtime_config_init(void) {
    runtime_config_t loaded = default_config;
#define DEFAULT_ENTRY(id, member, initial, min, max) {CONFIG_FIELD_##id, initial},
    stored_setting_t fields[] = { SETTINGS(DEFAULT_ENTRY) };
#undef DEFAULT_ENTRY
    if (settings_store_read(fields, sizeof(fields) / sizeof(fields[0])) == ESP_OK) {
        size_t index = 0;
#define LOAD_FIELD(id, member, initial, min, max) \
        if (in_range(fields[index].value, min, max)) loaded.member = fields[index].value; \
        ++index;
        SETTINGS(LOAD_FIELD)
#undef LOAD_FIELD
    } else {
        ESP_LOGW(CONFIG_TAG, "Cannot read runtime settings, using defaults");
    }
    if (loaded.voltage_max_mv <= loaded.voltage_min_mv) {
        loaded.voltage_min_mv = default_config.voltage_min_mv;
        loaded.voltage_max_mv = default_config.voltage_max_mv;
    }
    current_config = loaded;
}

void runtime_config_get(runtime_config_t *out) {
    if (!out) return;
    portENTER_CRITICAL(&config_mux);
    *out = current_config;
    portEXIT_CRITICAL(&config_mux);
}

void runtime_config_encode(uint8_t out[RUNTIME_CONFIG_WIRE_SIZE], uint16_t request_id) {
    runtime_config_t config;
    runtime_config_get(&config);
    write_u16(out, request_id);
    encode_values(&config, out + 2);
}

void runtime_config_result_encode(const runtime_config_result_t *result,
                                  uint8_t out[RUNTIME_CONFIG_RESULT_SIZE]) {
    write_u16(out, result->request_id);
    out[2] = (uint8_t)result->status;
    out[3] = (uint8_t)result->field;
}

static esp_err_t persist_config(const runtime_config_t *config) {
#define SAVE_FIELD(id, member, initial, min, max) {CONFIG_FIELD_##id, config->member},
    const stored_setting_t fields[] = { SETTINGS(SAVE_FIELD) };
#undef SAVE_FIELD
    return settings_store_write(fields, sizeof(fields) / sizeof(fields[0]));
}

static void set_current_config(const runtime_config_t *config) {
    portENTER_CRITICAL(&config_mux);
    current_config = *config;
    portEXIT_CRITICAL(&config_mux);
}

esp_err_t runtime_config_reset_defaults(void) {
    esp_err_t err = settings_store_reset();
    if (err != ESP_OK) {
        ESP_LOGE(CONFIG_TAG, "Factory config reset failed: %s", esp_err_to_name(err));
        return err;
    }
    set_current_config(&default_config);
    ESP_LOGW(CONFIG_TAG, "Factory config restored in NVS");
    return ESP_OK;
}

void runtime_config_apply_wire(const uint8_t *data, size_t length,
                               runtime_config_result_t *result) {
    if (!result) return;
    *result = (runtime_config_result_t) {
        .request_id = data && length >= 2 ? read_u16(data) : 0,
        .status = CONFIG_STATUS_FORMAT,
        .field = CONFIG_FIELD_NONE,
    };
    runtime_config_t candidate;
    if (!data || length != RUNTIME_CONFIG_WIRE_SIZE) return;
    decode_values(data + 2, &candidate);
    result->status = validate_config(&candidate, &result->field);
    if (result->status != CONFIG_STATUS_OK) return;

    esp_err_t err = persist_config(&candidate);
    if (err != ESP_OK) {
        result->status = CONFIG_STATUS_FLASH;
        ESP_LOGE(CONFIG_TAG, "Config NVS commit failed: %s", esp_err_to_name(err));
        return;
    }
    set_current_config(&candidate);
    ESP_LOGI(CONFIG_TAG, "Runtime config committed request=%u", (unsigned)result->request_id);
}
