#include "unity.h"
#include "runtime_config.h"
#include "nvs.h"

void runtime_config_tests_force_link(void) {}

TEST_CASE("global reset persists factory runtime config", "[config]") {
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_result_t result;
    runtime_config_encode(wire, 1);
    wire[2] = 50;  /* idle current: 50 mA */
    wire[3] = 0;
    wire[12] = 35; /* button delta: 3.5 C */
    wire[13] = 0;
    wire[16] = 0x40; /* low voltage threshold: 8 V */
    wire[17] = 0x1f;
    wire[20] = 0xe8; /* button signal: 1 s */
    wire[21] = 0x03;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_OK, result.status);

    runtime_config_t config;
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(50, config.idle_current_ma);
    TEST_ASSERT_EQUAL(35, config.button_delta_deci_c);
    TEST_ASSERT_EQUAL(8000, config.low_voltage_threshold_mv);
    TEST_ASSERT_EQUAL(1000, config.buzzer_button_ms);
    TEST_ASSERT_EQUAL(1, config.buzzer_enabled);
    TEST_ASSERT_EQUAL(200, config.charging_blink_interval_ms);
    TEST_ASSERT_EQUAL(100, config.wheel_min_speed_deci_kmh);
    TEST_ASSERT_EQUAL(2220, config.wheel_circumference_mm);

    runtime_config_encode(wire, 2);
    wire[26] = 0;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_OK, result.status);
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(0, config.buzzer_enabled);

    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(100, config.idle_current_ma);
    TEST_ASSERT_EQUAL(6600, config.voltage_min_mv);
    TEST_ASSERT_EQUAL(8400, config.voltage_max_mv);
    TEST_ASSERT_EQUAL(20, config.button_delta_deci_c);
    TEST_ASSERT_EQUAL(300, config.idle_timeout_s);
    TEST_ASSERT_EQUAL(5000, config.deep_sleep_ms);
    TEST_ASSERT_EQUAL(7000, config.low_voltage_threshold_mv);
    TEST_ASSERT_EQUAL(10, config.buzzer_low_delay_s);
    TEST_ASSERT_EQUAL(500, config.buzzer_button_ms);
    TEST_ASSERT_EQUAL(1000, config.buzzer_low_ms);
    TEST_ASSERT_EQUAL(1500, config.buzzer_combined_ms);
    TEST_ASSERT_EQUAL(1, config.buzzer_enabled);
    TEST_ASSERT_EQUAL(200, config.charging_blink_interval_ms);
    TEST_ASSERT_EQUAL(100, config.wheel_min_speed_deci_kmh);
    TEST_ASSERT_EQUAL(2220, config.wheel_circumference_mm);

    runtime_config_init(); /* Reload the committed blob as on the next boot. */
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(100, config.idle_current_ma);
    TEST_ASSERT_EQUAL(6600, config.voltage_min_mv);
    TEST_ASSERT_EQUAL(8400, config.voltage_max_mv);
    TEST_ASSERT_EQUAL(20, config.button_delta_deci_c);
    TEST_ASSERT_EQUAL(300, config.idle_timeout_s);
    TEST_ASSERT_EQUAL(5000, config.deep_sleep_ms);
    TEST_ASSERT_EQUAL(7000, config.low_voltage_threshold_mv);
    TEST_ASSERT_EQUAL(10, config.buzzer_low_delay_s);
    TEST_ASSERT_EQUAL(500, config.buzzer_button_ms);
    TEST_ASSERT_EQUAL(1000, config.buzzer_low_ms);
    TEST_ASSERT_EQUAL(1500, config.buzzer_combined_ms);
    TEST_ASSERT_EQUAL(1, config.buzzer_enabled);
}

TEST_CASE("wrong NVS size uses defaults until the next save", "[config]") {
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    uint8_t packet[RUNTIME_CONFIG_WIRE_SIZE + 1] = {7};
    runtime_config_encode(packet + 1, 0);
    packet[3] = 75;
    packet[27] = 0;
    nvs_handle_t handle;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("runtime_cfg", NVS_READWRITE, &handle));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_set_blob(handle, "values", packet, sizeof(packet)));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_commit(handle));
    nvs_close(handle);
    runtime_config_init();
    runtime_config_t config;
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(100, config.idle_current_ma);
    TEST_ASSERT_EQUAL(1, config.buzzer_enabled);
    TEST_ASSERT_EQUAL(7000, config.low_voltage_threshold_mv);
    size_t size = 0;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open("runtime_cfg", NVS_READONLY, &handle));
    TEST_ASSERT_EQUAL(ESP_OK, nvs_get_blob(handle, "values", NULL, &size));
    nvs_close(handle);
    TEST_ASSERT_EQUAL(sizeof(packet), size);
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 42);
    wire[2] = 88;
    runtime_config_result_t result;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_OK, result.status);
    runtime_config_init();
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(88, config.idle_current_ma);
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
}

TEST_CASE("configuration length and acknowledgement", "[config]") {
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE + 1] = {0};
    runtime_config_encode(wire, 0x1234);
    runtime_config_result_t result;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_FORMAT, result.status);
    runtime_config_apply_wire(wire, RUNTIME_CONFIG_WIRE_SIZE - 1, &result);
    uint8_t ack[RUNTIME_CONFIG_RESULT_SIZE];
    runtime_config_result_encode(&result, ack);
    const uint8_t expected[] = {0x34, 0x12, CONFIG_STATUS_FORMAT, CONFIG_FIELD_NONE};
    TEST_ASSERT_EQUAL(sizeof(expected), sizeof(ack));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, ack, sizeof(expected));
}

TEST_CASE("new reed and charging parameters are range validated", "[config]") {
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_result_t result;

    runtime_config_encode(wire, 5);
    wire[27] = 0;
    wire[28] = 0;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_RANGE, result.status);
    TEST_ASSERT_EQUAL(CONFIG_FIELD_CHARGING_BLINK_INTERVAL, result.field);

    runtime_config_encode(wire, 6);
    wire[29] = 0;
    wire[30] = 0;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_RANGE, result.status);
    TEST_ASSERT_EQUAL(CONFIG_FIELD_WHEEL_MIN_SPEED, result.field);

    runtime_config_encode(wire, 7);
    wire[31] = 1;
    wire[32] = 0;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_RANGE, result.status);
    TEST_ASSERT_EQUAL(CONFIG_FIELD_WHEEL_CIRCUMFERENCE, result.field);
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
}

TEST_CASE("runtime config accepts numeric values representable on the wire", "[config]") {
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 3);
    wire[4] = 0x40; /* lower: 40,000 mV */
    wire[5] = 0x9c;
    wire[6] = 0x50; /* upper: 50,000 mV */
    wire[7] = 0xc3;
    wire[2] = 0xff; /* idle current: maximum uint16 */
    wire[3] = 0xff;
    wire[8] = 0; /* timeout: zero */
    wire[9] = 0;
    wire[10] = 0;
    wire[11] = 0;
    wire[12] = 0; /* thermal delta: zero */
    wire[13] = 0;
    wire[20] = 0; /* button signal: zero */
    wire[21] = 0;
    runtime_config_result_t result;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_OK, result.status);
    runtime_config_t config;
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(40000, config.voltage_min_mv);
    TEST_ASSERT_EQUAL(50000, config.voltage_max_mv);
    TEST_ASSERT_EQUAL(65535, config.idle_current_ma);
    TEST_ASSERT_EQUAL(0, config.idle_timeout_s);
    TEST_ASSERT_EQUAL(0, config.button_delta_deci_c);
    TEST_ASSERT_EQUAL(0, config.buzzer_button_ms);
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
}

TEST_CASE("voltage upper bound must be strictly above lower bound", "[config]") {
    TEST_ASSERT_EQUAL(ESP_OK, runtime_config_reset_defaults());
    uint8_t wire[RUNTIME_CONFIG_WIRE_SIZE];
    runtime_config_encode(wire, 4);
    wire[6] = wire[4];
    wire[7] = wire[5];
    runtime_config_result_t result;
    runtime_config_apply_wire(wire, sizeof(wire), &result);
    TEST_ASSERT_EQUAL(CONFIG_STATUS_VOLTAGE_ORDER, result.status);
    TEST_ASSERT_EQUAL(CONFIG_FIELD_VOLTAGE_MAX, result.field);
    runtime_config_t config;
    runtime_config_get(&config);
    TEST_ASSERT_EQUAL(6600, config.voltage_min_mv);
    TEST_ASSERT_EQUAL(8400, config.voltage_max_mv);
}
