#pragma once

#include "board_config.h"

/* Preload before enabling the drivers or releasing a retained pad. */
static inline esp_err_t aux_outputs_idle(void) {
    esp_err_t err = gpio_set_level(BOARD_BUZZER_GPIO, 0);
    if (err == ESP_OK) err = gpio_set_level(BOARD_TEMP_EXCITE_GPIO, 1);
    return err;
}

static inline esp_err_t aux_outputs_init(void) {
    const gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << BOARD_BUZZER_GPIO) |
                        (1ULL << BOARD_TEMP_EXCITE_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = aux_outputs_idle();
    if (err == ESP_OK) err = gpio_config(&outputs);
    if (err == ESP_OK) err = gpio_hold_dis(BOARD_BUZZER_GPIO);
    if (err == ESP_OK) err = gpio_hold_dis(BOARD_TEMP_EXCITE_GPIO);
    return err;
}

/* The LED keeps indicating the last button sample. GPIO10 owns global hold. */
static inline esp_err_t aux_outputs_hold(void) {
    esp_err_t err = aux_outputs_idle();
    if (err == ESP_OK) err = gpio_hold_en(BOARD_BUZZER_GPIO);
    if (err == ESP_OK) err = gpio_hold_en(BOARD_TEMP_EXCITE_GPIO);
    if (err == ESP_OK) err = gpio_hold_en(BUTTON_LED_GPIO);
    return err;
}

/* Also used after partial failure. Attempt every release independently. */
static inline esp_err_t aux_outputs_release(void) {
    esp_err_t err = gpio_hold_dis(BOARD_BUZZER_GPIO);
    if (gpio_hold_dis(BOARD_TEMP_EXCITE_GPIO) != ESP_OK) err = ESP_FAIL;
    if (gpio_hold_dis(BUTTON_LED_GPIO) != ESP_OK) err = ESP_FAIL;
    return err;
}
