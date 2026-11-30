#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Battery voltage: BAT+ -> 1 MOhm -> ADC pin -> 1 MOhm -> GND, 100 nF from the ADC
 * pin to GND (the high resistors need it: the ADC samples from the capacitor).
 */
#define BATTERY_ADC_GPIO   8      // XIAO pad D9
#define BATTERY_DIVIDER    2      // (1M + 1M) / 1M

// Thresholds (resting voltage, read at wake before Wi-Fi and the panel). The LiPo
// has no protection board: the cutoff is the only guard against over-discharge.
#define BATTERY_LOW_MV       3550   // below: "BATTERY LOW" on the screen (~10% left)
#define BATTERY_EMPTY_MV     3400   // below: "charge me" screen, then no more updates
#define BATTERY_CHARGED_MV   3800   // above: clears LOW / EMPTY again (hysteresis)

typedef struct {
    int raw;          /**< ADC reading 0..4095, averaged */
    int pin_mv;       /**< voltage at the pin (calibrated) */
    int battery_mv;   /**< pin_mv x BATTERY_DIVIDER */
} battery_reading_t;

/** Set up the ADC. Returns false if the pin is not an ADC pin or setup failed. */
bool battery_init(void);

/** Read the battery (several samples averaged). Returns false on an ADC error. */
bool battery_read(battery_reading_t *r);
