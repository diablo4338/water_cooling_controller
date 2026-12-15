#include <stdio.h>
#include <string.h>

#include "nvs.h"
#include "runtime_config.h"

static uint8_t stored_blob[64];
static size_t stored_length;
static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

esp_err_t nvs_open(const char *namespace_name, int mode, nvs_handle_t *handle) {
    (void)namespace_name;
    if (!handle || (mode == NVS_READONLY && stored_length == 0)) return ESP_FAIL;
    *handle = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value,
                       size_t *length) {
    (void)key;
    if (handle != 1 || !length || stored_length == 0) return ESP_FAIL;
    if (*length < stored_length) {
        *length = stored_length;
        return ESP_FAIL;
    }
    memcpy(out_value, stored_blob, stored_length);
    *length = stored_length;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key,
                       const void *value, size_t length) {
    (void)key;
    if (handle != 1 || !value || length > sizeof(stored_blob)) return ESP_FAIL;
    memcpy(stored_blob, value, length);
    stored_length = length;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    return handle == 1 ? ESP_OK : ESP_FAIL;
}

void nvs_close(nvs_handle_t handle) {
    (void)handle;
}

static uint16_t read_u16(const uint8_t *wire, size_t offset) {
    return (uint16_t)wire[offset] | ((uint16_t)wire[offset + 1U] << 8);
}

static void write_u16(uint8_t *wire, size_t offset, uint16_t value) {
    wire[offset] = (uint8_t)value;
    wire[offset + 1U] = (uint8_t)(value >> 8);
}

static void test_round_trip_and_ranges(void) {
    CHECK(runtime_config_reset_defaults() == ESP_OK);
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 0x1234);
    CHECK(sizeof(wire) == 34U);
    CHECK(wire[0] == 0x34U && wire[1] == 0x12U);
    const uint8_t expected[] = {
        0x34, 0x12, 0x64, 0, 0xc8, 0x19, 0xd0, 0x20, 0x2c, 1, 0, 0, 0x14, 0, 0x88, 0x13,
        0x58, 0x1b, 10, 0, 0xf4, 1, 0xe8, 3, 0xdc, 5, 1, 0xc8, 0, 100, 0, 0xac, 8, 0,
    };
    CHECK(sizeof(expected) == sizeof(wire) && !memcmp(wire, expected, sizeof(expected)));
    CHECK(read_u16(wire, 27) == 200U);
    CHECK(read_u16(wire, 29) == 100U);
    CHECK(read_u16(wire, 31) == 2220U);

    runtime_config_result_t result;
    write_u16(wire, 27, 200U);
    write_u16(wire, 29, 1200U);
    write_u16(wire, 31, 3000U);
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_OK);
    runtime_config_t config;
    runtime_config_get(&config);
    CHECK(config.charging_blink_interval_ms == 200U);
    CHECK(config.wheel_min_speed_deci_kmh == 1200U);
    CHECK(config.wheel_circumference_mm == 3000U);

    write_u16(wire, 27, 199U);
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_RANGE);
    CHECK(result.field == CONFIG_FIELD_CHARGING_BLINK_INTERVAL);
    uint8_t ack[RUNTIME_CONFIG_RESULT_SIZE];
    runtime_config_result_encode(&result, ack);
    CHECK(sizeof(ack) == 4 && !memcmp(ack, (uint8_t[]){0x34, 0x12, 2, 14}, 4));
    CHECK(runtime_config_reset_defaults() == ESP_OK);
}

static void test_only_current_format_is_accepted(void) {
    CHECK(runtime_config_reset_defaults() == ESP_OK);
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 1);
    write_u16(wire, 2, 77);
    runtime_config_result_t result;
    runtime_config_apply_wire(wire, sizeof(wire) - 1, &result);
    CHECK(result.status == CONFIG_STATUS_FORMAT);
    CHECK(result.request_id == 1);
    uint8_t oversized[RUNTIME_CONFIG_WIRE_SIZE + 1] = {0};
    memcpy(oversized, wire, sizeof(wire));
    runtime_config_apply_wire(oversized, sizeof(oversized), &result);
    CHECK(result.status == CONFIG_STATUS_FORMAT);
    CHECK(stored_length == 32 && read_u16(stored_blob, 0) == 100);
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_OK);
    runtime_config_init();
    runtime_config_t config;
    runtime_config_get(&config);
    CHECK(config.idle_current_ma == 77);
    CHECK(stored_length == 32 && !memcmp(stored_blob, wire + 2, stored_length));
    memmove(stored_blob + 3, stored_blob, stored_length);
    stored_blob[0] = 7;
    stored_blob[1] = stored_blob[2] = 0;
    stored_length += 3;
    uint8_t previous[35];
    memcpy(previous, stored_blob, sizeof(previous));
    runtime_config_init();
    runtime_config_get(&config);
    CHECK(config.idle_current_ma == 100);
    CHECK(stored_length == sizeof(previous) && !memcmp(stored_blob, previous, sizeof(previous)));
    write_u16(wire, 2, 88);
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_OK);
    runtime_config_init();
    runtime_config_get(&config);
    CHECK(config.idle_current_ma == 88);
    CHECK(stored_length == 32 && !memcmp(stored_blob, wire + 2, stored_length));
    stored_length--;
    runtime_config_init();
    runtime_config_get(&config);
    CHECK(config.idle_current_ma == 100);
    CHECK(runtime_config_reset_defaults() == ESP_OK);
}

static void test_circumference_boundaries(void) {
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 0);
    runtime_config_result_t result;
    const uint16_t values[] = {899, 900, 10000, 10001};
    for (size_t i = 0; i < 4; ++i) {
        write_u16(wire, 31, values[i]);
        runtime_config_apply_wire(wire, sizeof(wire), &result);
        CHECK(result.status == ((i == 0 || i == 3) ? CONFIG_STATUS_RANGE : CONFIG_STATUS_OK));
    }
    CHECK(runtime_config_reset_defaults() == ESP_OK);
}

int main(void) {
    test_round_trip_and_ranges();
    test_only_current_format_is_accepted();
    test_circumference_boundaries();
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 99);
    runtime_config_result_t result;
    wire[33] = SLEEP_TYPE_LIGHT;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_OK);
    runtime_config_init();
    runtime_config_t config;
    runtime_config_get(&config);
    CHECK(config.sleep_type == SLEEP_TYPE_LIGHT);
    wire[33] = 2;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    CHECK(result.status == CONFIG_STATUS_RANGE);
    CHECK(result.field == CONFIG_FIELD_SLEEP_TYPE);
    CHECK(runtime_config_reset_defaults() == ESP_OK);
    if (failures != 0) {
        fprintf(stderr, "%d runtime config assertions failed\n", failures);
        return 1;
    }
    puts("runtime config host tests passed");
    return 0;
}
