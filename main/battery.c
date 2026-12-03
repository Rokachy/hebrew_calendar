#include "battery.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "driver/gpio.h"

static const char *TAG = "BATT";

#define SAMPLES  16

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t cali;
static adc_channel_t channel;

bool battery_init(void) {
    adc_unit_t unit;
    if (adc_oneshot_io_to_channel(BATTERY_ADC_GPIO, &unit, &channel) != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d is not an ADC pin", BATTERY_ADC_GPIO);
        return false;
    }
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = unit };
    if (adc_oneshot_new_unit(&unit_cfg, &adc) != ESP_OK) return false;

    // 12 dB: measures up to ~3.1 V at the pin; a full LiPo gives 4.2 / 2 = 2.1 V
    adc_oneshot_chan_cfg_t chan_cfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_oneshot_config_channel(adc, channel, &chan_cfg) != ESP_OK) return false;

    // Factory calibration in eFuse -> millivolts
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = unit, .chan = channel, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &cali) != ESP_OK) {
        ESP_LOGW(TAG, "No ADC calibration: millivolts are estimates");
        cali = NULL;
    }
    ESP_LOGI(TAG, "Battery on GPIO%d (ADC%d channel %d), divider x%d",
             BATTERY_ADC_GPIO, unit + 1, channel, BATTERY_DIVIDER);
    return true;
}

bool battery_usb_present(void) {
#if BATTERY_USB_GPIO >= 0
    static bool configured;
    if (!configured) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << BATTERY_USB_GPIO,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,   // the divider pulls down
        };
        gpio_config(&io);
        configured = true;
    }
    return gpio_get_level(BATTERY_USB_GPIO) == 1;
#else
    return false;
#endif
}

void battery_enable_usb_wakeup(void) {
#if BATTERY_USB_GPIO >= 0
    // Already there: it would wake again at once (then the caller stays awake instead)
    if (battery_usb_present()) return;
    esp_sleep_enable_ext1_wakeup_io(1ULL << BATTERY_USB_GPIO, ESP_EXT1_WAKEUP_ANY_HIGH);
#endif
}

bool battery_read(battery_reading_t *r) {
    int sum = 0, dummy;
    // The first conversion after setup reads low (3.95 V instead of 4.01 V): drop it
    if (adc_oneshot_read(adc, channel, &dummy) != ESP_OK) return false;
    for (int i = 0; i < SAMPLES; i++) {
        int raw;
        if (adc_oneshot_read(adc, channel, &raw) != ESP_OK) return false;
        sum += raw;
    }
    r->raw = sum / SAMPLES;
    if (!cali || adc_cali_raw_to_voltage(cali, r->raw, &r->pin_mv) != ESP_OK) {
        r->pin_mv = r->raw * 3100 / 4095;   // rough, without calibration
    }
    r->battery_mv = r->pin_mv * BATTERY_DIVIDER;
    return true;
}
