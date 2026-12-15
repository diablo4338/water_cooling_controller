#include "load_output.h"

#include "driver/gpio.h"
#include "esp_err.h"

#define LOAD_ENABLE_GPIO GPIO_NUM_3
#define LOAD_DC_GPIO GPIO_NUM_10

/* Access serialized by the executor and the sleep gate. */
static bool s_configured;

static esp_err_t write_levels(bool enabled) {
    esp_err_t err;
    /* Disable the supply before switching off the inverted DC control. */
    if (!enabled) {
        err = gpio_set_level(LOAD_ENABLE_GPIO, 0);
        if (err != ESP_OK) return err;
    }
    err = gpio_set_level(LOAD_DC_GPIO, enabled ? 0 : 1);
    if (err != ESP_OK) return err;
    if (enabled) return gpio_set_level(LOAD_ENABLE_GPIO, 1);
    return ESP_OK;
}

static esp_err_t read_levels(bool expected_enabled, bool *matches) {
    if (!matches) return ESP_ERR_INVALID_ARG;

    int enable_level = gpio_get_level(LOAD_ENABLE_GPIO);
    int dc_level = gpio_get_level(LOAD_DC_GPIO);
    if ((enable_level != 0 && enable_level != 1) ||
        (dc_level != 0 && dc_level != 1)) {
        return ESP_FAIL;
    }

    *matches = enable_level == (expected_enabled ? 1 : 0) &&
               dc_level == (expected_enabled ? 0 : 1);
    return ESP_OK;
}

esp_err_t load_output_verify(bool expected_enabled, bool *matches) {
    if (!s_configured) return ESP_ERR_INVALID_STATE;
    return read_levels(expected_enabled, matches);
}

static esp_err_t confirm_levels(bool enabled) {
    bool matches = false;
    esp_err_t err = read_levels(enabled, &matches);
    if (err != ESP_OK) return err;
    return matches ? ESP_OK : ESP_FAIL;
}

esp_err_t load_output_set(bool enabled) {
    /* Without a retained output the first command also configures the pins. */
    if (!s_configured) return load_output_restore(enabled);
    esp_err_t err = write_levels(enabled);
    return err == ESP_OK ? confirm_levels(enabled) : err;
}

esp_err_t load_output_restore(bool enabled) {
    s_configured = false;
    /* Preload output latches before enabling output drivers or releasing hold. */
    esp_err_t err = write_levels(enabled);
    if (err != ESP_OK) return err;
    const gpio_config_t config = {
        .pin_bit_mask = (1ULL << LOAD_ENABLE_GPIO) | (1ULL << LOAD_DC_GPIO),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&config);
    if (err != ESP_OK) return err;
    err = write_levels(enabled);
    if (err != ESP_OK) return err;
    /* Per-pin hold bridges wakeup until the restored configuration is ready. */
    gpio_deep_sleep_hold_dis();
    err = gpio_hold_dis(LOAD_DC_GPIO);
    esp_err_t enable_err = gpio_hold_dis(LOAD_ENABLE_GPIO);
    esp_err_t check = confirm_levels(enabled);
    if (err != ESP_OK) return err;
    if (enable_err != ESP_OK) return enable_err;
    s_configured = check == ESP_OK;
    return check;
}

esp_err_t load_output_hold(void) {
    esp_err_t err = gpio_hold_en(LOAD_ENABLE_GPIO);
    if (err != ESP_OK) return err;
    err = gpio_hold_en(LOAD_DC_GPIO);
    if (err != ESP_OK) return err;
    gpio_deep_sleep_hold_en();
    return ESP_OK;
}
