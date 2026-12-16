#include "load_output.h"

#include "board_config.h"

/* Access serialized by the executor and the sleep gate. */
static bool s_configured;

static esp_err_t write_level(bool enabled) {
    return gpio_set_level(BOARD_LOAD_GPIO, enabled ? 1 : 0);
}

static esp_err_t read_level(bool expected_enabled, bool *matches) {
    if (!matches) return ESP_ERR_INVALID_ARG;
    int level = gpio_get_level(BOARD_LOAD_GPIO);
    if (level != 0 && level != 1) return ESP_FAIL;
    *matches = level == (expected_enabled ? 1 : 0);
    return ESP_OK;
}

esp_err_t load_output_verify(bool expected_enabled, bool *matches) {
    if (!s_configured) return ESP_ERR_INVALID_STATE;
    return read_level(expected_enabled, matches);
}

static esp_err_t confirm_level(bool enabled) {
    bool matches = false;
    esp_err_t err = read_level(enabled, &matches);
    if (err != ESP_OK) return err;
    return matches ? ESP_OK : ESP_FAIL;
}

esp_err_t load_output_set(bool enabled) {
    /* Without a retained output the first command also configures the pin. */
    if (!s_configured) return load_output_restore(enabled);
    esp_err_t err = write_level(enabled);
    return err == ESP_OK ? confirm_level(enabled) : err;
}

esp_err_t load_output_restore(bool enabled) {
    s_configured = false;
    /* Preload the output latch before enabling the output driver or releasing hold. */
    esp_err_t err = write_level(enabled);
    if (err != ESP_OK) return err;
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << BOARD_LOAD_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&config);
    if (err != ESP_OK) return err;
    err = write_level(enabled);
    if (err != ESP_OK) return err;
    /* Per-pin hold bridges wakeup until the restored configuration is ready. */
    gpio_deep_sleep_hold_dis();
    err = gpio_hold_dis(BOARD_LOAD_GPIO);
    esp_err_t check = confirm_level(enabled);
    if (err != ESP_OK) return err;
    s_configured = check == ESP_OK;
    return check;
}

esp_err_t load_output_hold(void) {
    esp_err_t err = gpio_hold_en(BOARD_LOAD_GPIO);
    if (err != ESP_OK) return err;
    gpio_deep_sleep_hold_en();
    return ESP_OK;
}
