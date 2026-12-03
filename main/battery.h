#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Battery voltage: BAT+ -> 1 MOhm -> ADC pin -> 1 MOhm -> GND, 100 nF from the ADC
 * pin to GND (the high resistors need it: the ADC samples from the capacitor).
 */
#define BATTERY_ADC_GPIO   8      // XIAO pad D9
#define BATTERY_DIVIDER    2      // (1M + 1M) / 1M

/*
 * USB power (charger plugged in): 5V pad -> 100 kOhm -> D10 -> 200 kOhm -> GND.
 * The 5V pad measured 4.5-5.1 V on USB (port, cable) -> 3.0-3.4 V, a clear HIGH
 * (>2.5 V); 5.25 V (USB max) -> 3.5 V, still below the 3.6 V limit, and the 100k
 * limits any current to microamps. 180 kOhm would keep it under 3.3 V (optional).
 * 0.18 V on battery alone -> 0.12 V, LOW.
 * Only draws current while USB is there. Wakes the chip from deep sleep.
 * Must be wired: the pin has no pull resistor (it would spoil the divider), an
 * open pin reads at random. Set BATTERY_USB_GPIO to -1 to disable.
 */
#define BATTERY_USB_GPIO   9      // XIAO pad D10
#define BATTERY_FULL_MV    4150   // on USB and above: "full", below: "charging"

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

/** True while USB power (a charger) is connected */
bool battery_usb_present(void);

/** Before deep sleep: wake up when USB power appears. Does nothing if it is already there. */
void battery_enable_usb_wakeup(void);
