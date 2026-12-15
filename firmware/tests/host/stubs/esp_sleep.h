#pragma once
#include "esp_err.h"
#include <stdint.h>

#define ESP_SLEEP_WAKEUP_GPIO 1
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t us);
esp_err_t esp_sleep_enable_gpio_wakeup(void);
esp_err_t esp_sleep_disable_wakeup_source(int source);
esp_err_t esp_light_sleep_start(void);
void esp_deep_sleep_start(void);
int esp_sleep_get_wakeup_cause(void);
