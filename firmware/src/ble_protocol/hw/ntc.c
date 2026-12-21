#include "ntc.h"
#include "ntc_conversion.h"
#include "board_config.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali_scheme.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// GPIO0 on ESP32-C3. Q6 is off at reset via R12.
#define NTC_CHANNEL ADC_CHANNEL_0
#define NTC_ATTEN ADC_ATTEN_DB_6

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t cal;

static bool ntc_init(void) {
    if (cal) return true;
    const gpio_config_t gate = {
        .pin_bit_mask = 1ULL << BOARD_TEMP_EXCITE_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_set_level(BOARD_TEMP_EXCITE_GPIO, 1) != ESP_OK ||
        gpio_config(&gate) != ESP_OK) return false;

    const adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
    const adc_oneshot_chan_cfg_t channel = {
        .atten = NTC_ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    const adc_cali_curve_fitting_config_t curve = {
        .unit_id = ADC_UNIT_1, .chan = NTC_CHANNEL,
        .atten = NTC_ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (!adc && adc_oneshot_new_unit(&unit, &adc) != ESP_OK) return false;
    return adc_oneshot_config_channel(adc, NTC_CHANNEL, &channel) == ESP_OK &&
           adc_cali_create_scheme_curve_fitting(&curve, &cal) == ESP_OK;
}

float ntc_read_celsius(void) {
    // TEMPORARY MOCK: The NTC circuit is unpopulated. Simulate an open
    // circuit at J3 (NAN) without enabling Q6 or reading the ADC.
    // Once populated, set mock_ntc_open = false and rebuild the firmware.
    const bool mock_ntc_open = true;
    if (mock_ntc_open) return NAN;

    if (!ntc_init()) return NAN;
    int total_mv = 0;
    const int samples = 8;
    esp_err_t err = gpio_set_level(BOARD_TEMP_EXCITE_GPIO, 0);
    if (err == ESP_OK) {
        // C16 with R18 + (R17 || R29 || NTC) has a time constant <= 1.3 ms.
        vTaskDelay(pdMS_TO_TICKS(10) + 1);
        for (int i = 0; i < samples; ++i) {
            int raw, mv;
            err = adc_oneshot_read(adc, NTC_CHANNEL, &raw);
            if (err != ESP_OK) break;
            err = adc_cali_raw_to_voltage(cal, raw, &mv);
            if (err != ESP_OK) break;
            total_mv += mv;
        }
    }
    if (gpio_set_level(BOARD_TEMP_EXCITE_GPIO, 1) != ESP_OK || err != ESP_OK) return NAN;
    return ntc_mv_to_celsius((float)total_mv / samples);
}
