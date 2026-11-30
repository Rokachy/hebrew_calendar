#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Keeps the ESP32's clock (RTC) set to Israel local time.
 *
 * The RTC keeps running in deep sleep, so Wi-Fi is only used when needed:
 *  - the time is not valid (first start or after power loss), or
 *  - the last internet sync is older than TIME_RESYNC_DAYS (RTC drift);
 *    every day on mains power, see power_config.h. Sooner while the clock
 *    calibration is new (after the first power-on): 6 h, 1, 3, 7 days.
 * Each sync measures how far the clock was off and refines a correction for the
 * internal RC oscillator (kept in NVS), see time_correct_after_sleep().
 * Wi-Fi is switched off again before returning, to free its RAM for LVGL.
 */

#include "power_config.h"

#if POWER_SOURCE == POWER_MAINS
#define TIME_RESYNC_DAYS  1
#else
#define TIME_RESYNC_DAYS  30
#endif

/** First thing after a wake: move the clock by the calibrated error of the deep sleep */
void time_correct_after_sleep(void);

/**
 * Just before deep sleep: the sleep timer value for `real_us` of real time (the
 * timer runs on the same RC oscillator). Also records when the sleep began.
 */
uint64_t time_sleep_duration_us(uint64_t real_us);

/** Set the timezone and sync over Wi-Fi if needed. Returns true if the time is valid. */
bool time_sync_ensure(void);

/**
 * Testing without Wi-Fi: set the timezone and, if the clock is not valid yet, set it
 * to the given Israel local time. Never uses Wi-Fi. Returns true (the time is valid).
 */
bool time_use_test_clock(int year, int month, int day, int hour, int minute);

/** Only set the timezone (no Wi-Fi): for when the clock is valid and Wi-Fi must be avoided */
void time_set_timezone(void);

/** True once the clock has been set (after 2024-01-01) */
bool time_is_valid(void);

/*
 * Drift statistics (testing): get the internet time and compare it with the
 * ESP32's own clock WITHOUT setting the clock, so the difference keeps growing by
 * the clock's drift since it was last set. Counts every attempt.
 * Returns false if the clock was just set or there was no answer.
 */
bool time_sync_measure_drift(void);

typedef struct {
    uint32_t tries;       /**< internet time requests since power-on */
    uint32_t ok;          /**< ... that got an answer */
    bool drift_valid;     /**< a drift measurement exists */
    int32_t drift_ms;     /**< internet time - own clock (+ = own clock is slow) */
    int32_t hours_x10;    /**< hours since the clock was set, x10 */
    int32_t cal_ppb;      /**< clock correction (+ = the clock runs slow) */
    uint8_t cal_count;    /**< measurements in the correction */
} time_stats_t;

void time_sync_get_stats(time_stats_t *st);
