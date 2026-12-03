#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "epaper_uc8179.h"
#include "esp_attr.h"
#include "soc/rtc.h"
#include "lvgl.h"
#include "epd_lvgl_port.h"
#include "epd_panel.h"
#include "ui_calendar.h"
#include "time_sync.h"
#include "power_config.h"
#include "location.h"
#include "user_data.h"
#include "battery.h"

static const char *TAG = "MAIN";

// LVGL rendering (fonts, BiDi) needs more stack than the 8 KB main task
#define LVGL_TASK_STACK_SIZE (16 * 1024)

// No valid time (e.g. Wi-Fi down after a power loss): try again after this
#define RETRY_SLEEP_MIN      15

// Daily screen update, local time. Half an hour after midnight: margin for the
// clock drift (the internal RC; ~1 min/day before calibration), so it never shows
// the day before. A wake that turns out early sleeps on (planned_update_at).
#define UPDATE_HOUR          0
#define UPDATE_MINUTE        30

// Testing: wake every N seconds instead of the normal schedule. 0 = normal
// operation (00:30, and sunset on mains power - see power_config.h). E.g. 3600
// wakes on the full hour of the ESP32's own clock for a clock-drift test: the
// wake log line ("Wake 11:00:00.012") is compared with the PC clock in the UART log.
#define TEST_SLEEP_SECONDS   0

// Testing without Wi-Fi (e.g. no antenna): start the clock at this Israel local time
// (year, month, day, hour, minute) after a power-on / reset; deep sleep keeps it
// running. Comment out for normal operation (internet time).
// #define TEST_LOCAL_TIME      2026, 10, 31, 12, 0

// Battery test: no screen, no Wi-Fi, no sleep - log the battery voltage every
// 2 s forever (compare with a multimeter). Comment out for normal operation.
// #define TEST_BATTERY

// No battery checks on mains power (there may be no battery at all)
#define USE_BATTERY          (POWER_SOURCE == POWER_BATTERY)
// Battery empty: wake this often only to read the voltage (no Wi-Fi, no screen),
// and carry on once it has been charged
#define BATTERY_CHECK_HOURS  24
// On USB power the chip stays awake (USB log works); battery logged this often
#define USB_LOG_SECONDS      60

// Screen updates since the last power-on / reset. Kept in RTC memory: survives deep
// sleep, cleared by a power loss or a crash - so on the screen ("#12") it shows
// whether the device has been running without resets.
static RTC_DATA_ATTR uint32_t update_count;

// Battery state, kept across deep sleep (hysteresis: see BATTERY_CHARGED_MV)
static RTC_DATA_ATTR bool battery_low, battery_empty;
static battery_reading_t battery;
static bool battery_valid;
static bool on_usb;                 // USB power (charger) at this wake

// Own-clock time (us since 1970) the last deep sleep was meant to end; 0 = none
static RTC_DATA_ATTR int64_t planned_wake_us;
// The screen update the last deep sleep was for; 0 = none (e.g. after power-on)
static RTC_DATA_ATTR time_t planned_update_at;
// How late this wake was by the own clock (boot time + timer error), for the note
static int32_t wake_late_ms;
static bool wake_late_valid;

static int64_t clock_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

/** Log the own-clock wake time and how far it is from the planned wake */
static void log_wake_time(void) {
    int64_t now_us = clock_now_us();
    time_t now = (time_t)(now_us / 1000000);
    struct tm local;
    localtime_r(&now, &local);
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", &local);
    if (planned_wake_us > 0) {
        wake_late_ms = (int32_t)((now_us - planned_wake_us) / 1000);
        wake_late_valid = true;
        ESP_LOGI(TAG, "Wake %s.%03d by own clock, %+ld ms after the planned wake", buf,
                 (int)(now_us % 1000000 / 1000), (long)wake_late_ms);
    } else {
        ESP_LOGI(TAG, "Wake %s.%03d by own clock", buf, (int)(now_us % 1000000 / 1000));
    }
    planned_wake_us = 0;
}

/** Wake sources besides the timer, just before every deep sleep */
static void prepare_deep_sleep(void) {
    if (USE_BATTERY) {
        battery_enable_usb_wakeup();   // charger plugged in: wake and show it
    }
}

static void deep_sleep_for(time_t seconds) {
    prepare_deep_sleep();
    ESP_LOGI(TAG, "Deep sleep for %lld s", (long long)seconds);
    esp_sleep_enable_timer_wakeup(time_sleep_duration_us((uint64_t)seconds * 1000000ULL));
    esp_deep_sleep_start();
}

/**
 * Sleep until the next multiple of `period` seconds on the own clock. The sleep is
 * measured from now, so the time spent awake (Wi-Fi, ~20 s panel refresh) is not
 * added to the period. Local time is UTC + whole hours, so 3600 wakes on the hour.
 */
static void deep_sleep_until_next(time_t period) {
    int64_t period_us = (int64_t)period * 1000000;
    int64_t now_us = clock_now_us();
    int64_t wake_us = (now_us / period_us + 1) * period_us;
    if (wake_us - now_us < 60 * 1000000LL) {
        wake_us += period_us;   // too close: skip to the one after
    }
    planned_wake_us = wake_us;
    prepare_deep_sleep();
    ESP_LOGI(TAG, "Deep sleep for %lld.%03lld s", (long long)((wake_us - now_us) / 1000000),
             (long long)((wake_us - now_us) % 1000000 / 1000));
    esp_sleep_enable_timer_wakeup(time_sleep_duration_us((uint64_t)(wake_us - now_us)));
    esp_deep_sleep_start();
}

/**
 * The next screen update: UPDATE_HOUR:UPDATE_MINUTE tomorrow, and on mains
 * power also today's sunset (when the Hebrew date changes) if it is still ahead.
 */
static time_t next_update_at(void) {
    time_t now = time(NULL);
    struct tm wake;
    localtime_r(&now, &wake);

#if POWER_SOURCE == POWER_MAINS
    time_t sunset;
    if (city_sunrise_sunset(&loc_main, wake.tm_year + 1900, wake.tm_mon + 1, wake.tm_mday,
                            false, &sunset) && sunset - now >= 60) {
        return sunset + 60;   // a minute late: surely after sunset
    }
#endif

    wake.tm_mday += 1;
    wake.tm_hour = UPDATE_HOUR;
    wake.tm_min = UPDATE_MINUTE;
    wake.tm_sec = 0;
    wake.tm_isdst = -1;
    time_t wake_at = mktime(&wake);
    return wake_at > now ? wake_at : now + 60;
}

/** Sleep until the next screen update */
static void deep_sleep_until_next_update(void) {
    if (TEST_SLEEP_SECONDS > 0) {
        deep_sleep_until_next(TEST_SLEEP_SECONDS);
    }
    planned_update_at = next_update_at();
    deep_sleep_for(planned_update_at - time(NULL));
}

/**
 * On USB power: stay awake (the USB log keeps working) until USB is unplugged or
 * `update_at` (own clock) is reached, then a 1 s deep sleep starts a normal wake
 * that draws the screen again (without / with the new date). Deep sleep rather
 * than a restart: RTC memory (clock sync, counters) is kept.
 */
static void stay_up_on_usb(time_t update_at) {
    ESP_LOGI(TAG, "On USB power: staying awake for up to %lld s (until unplugged or the next update)",
             (long long)(update_at - time(NULL)));
    int64_t last_log_us = esp_timer_get_time();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!battery_usb_present()) {
            ESP_LOGI(TAG, "USB unplugged: redraw on battery");
            break;
        }
        if (time(NULL) >= update_at) {
            ESP_LOGI(TAG, "Update due");
            break;
        }
        if (esp_timer_get_time() - last_log_us >= USB_LOG_SECONDS * 1000000LL) {
            last_log_us = esp_timer_get_time();
            battery_reading_t b;
            if (battery_read(&b)) {
                ESP_LOGI(TAG, "Battery %d mV (%s)", b.battery_mv,
                         b.battery_mv >= BATTERY_FULL_MV ? "full" : "charging");
            }
        }
    }
    deep_sleep_for(1);
}

/**
 * Debug text for the bottom line (English):
 *   "4.12V  #15  drift +1.8s/26.0h (+50s/30d)  cal +2083ppm"
 * battery voltage (with "BATTERY LOW" / "BATTERY EMPTY" in front), update counter,
 * clock drift at the last internet sync before setting the clock (what the
 * calibration missed) and the same drift scaled to 30 days, the clock correction.
 * Integers only (no float formatting needed).
 */
static void format_debug_note(char *buf, size_t len) {
    time_stats_t st;
    time_sync_get_stats(&st);
    int n = 0;
    if (battery_valid) {
        n = snprintf(buf, len, "%s%d.%02dV%s  ",
                     battery_empty ? "BATTERY EMPTY - CHARGE ME " : battery_low ? "BATTERY LOW " : "",
                     battery.battery_mv / 1000, battery.battery_mv % 1000 / 10,
                     !on_usb ? "" : battery.battery_mv >= BATTERY_FULL_MV ? " full" : " charging");
        if (n < 0 || (size_t)n >= len) return;
    }
    n += snprintf(buf + n, len - n, "#%lu", (unsigned long)update_count);
    // Internet-time answers / tries: 100% where the calendar hangs, not shown any more
    // n += snprintf(buf + n, len - n, "  NTP %lu/%lu", (unsigned long)st.ok, (unsigned long)st.tries);
    if (st.drift_valid && st.hours_x10 > 0 && n > 0 && (size_t)n < len) {
        long tenths = labs((long)st.drift_ms) / 100;                          // drift in 0.1 s
        long month_s = labs((long)((int64_t)st.drift_ms * 7200 / st.hours_x10 / 1000));
        char sign = st.drift_ms < 0 ? '-' : '+';
        n += snprintf(buf + n, len - n, "  drift %c%ld.%lds/%ld.%ldh (%c%lds/30d)",
                      sign, tenths / 10, tenths % 10, (long)st.hours_x10 / 10, (long)st.hours_x10 % 10,
                      sign, month_s);
    }
    if (st.cal_count > 0 && n > 0 && (size_t)n < len) {
        n += snprintf(buf + n, len - n, "  cal %+ldppm", (long)(st.cal_ppb / 1000));
    }
    if (wake_late_valid && n > 0 && (size_t)n < len) {
        snprintf(buf + n, len - n, "  wake %+ldms", (long)wake_late_ms);
    }
}

/**
 * Read the battery and update the LOW / EMPTY state. When it was already empty and
 * is still not charged: sleep again right away (the "charge me" screen stays on).
 * On USB power the battery is charging: never empty, carry on normally.
 */
static void check_battery(void) {
    on_usb = battery_usb_present();
    if (on_usb) {
        epaper_light_sleep_busy = false;   // keep the USB log during the refresh
    }
    if (!battery_init() || !battery_read(&battery)) {
        ESP_LOGE(TAG, "Battery not readable");
        return;
    }
    battery_valid = true;
    int mv = battery.battery_mv;
    ESP_LOGI(TAG, "Battery %d mV%s", mv, on_usb ? ", on USB power" : "");

    if (on_usb) {
        battery_empty = false;             // the charger feeds the board
        if (mv >= BATTERY_CHARGED_MV) battery_low = false;
    } else if (mv >= BATTERY_CHARGED_MV) {
        battery_low = battery_empty = false;
    } else if (battery_empty) {
        ESP_LOGW(TAG, "Battery still empty, screen not updated");
        deep_sleep_for(BATTERY_CHECK_HOURS * 3600);
    } else if (mv < BATTERY_EMPTY_MV) {
        battery_empty = battery_low = true;   // last screen: "charge me"
        ESP_LOGW(TAG, "Battery EMPTY: last screen update");
    } else if (mv < BATTERY_LOW_MV) {
        battery_low = true;
    }
}

/** Draw today's calendar once, then deep sleep until the next update */
static void display_task(void *arg) {
    lv_init();
    epd_lvgl_port_init(&epd_panel_ops);

    time_t now = time(NULL);
    struct tm today;
    localtime_r(&now, &today);

    ui_calendar_create();
    ui_calendar_update(&today);

    char note[96];
    update_count++;
    format_debug_note(note, sizeof(note));
    ui_calendar_set_note(note);

    ESP_LOGI(TAG, "Update %s, free internal heap: %u bytes", note,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    // Render and send to the panel now (blocks ~20 s for the panel refresh)
    lv_refr_now(NULL);

    if (battery_empty) {
        deep_sleep_for(BATTERY_CHECK_HOURS * 3600);   // no more updates until charged
    }
    if (USE_BATTERY && battery_usb_present()) {
        stay_up_on_usb(next_update_at());
    }
    deep_sleep_until_next_update();
}

void app_main(void) {
    // Bit mask of esp_sleep_wakeup_cause_t; 0 = power-on / reset, timer = deep-sleep wake
    ESP_LOGI(TAG, "=== Hebrew calendar, GDEM075F52 === (wake causes 0x%lx)",
             (unsigned long)esp_sleep_get_wakeup_causes());
    ESP_LOGI(TAG, "RTC slow clock: %s", rtc_clk_slow_src_get() == SOC_RTC_SLOW_CLK_SRC_XTAL32K
                                            ? "32.768 kHz crystal" : "internal RC (NOT the crystal)");

#ifdef TEST_BATTERY
    if (battery_init()) {
        while (true) {
            battery_reading_t b;
            if (battery_read(&b)) {
                ESP_LOGI(TAG, "Battery %d.%03d V  (pin %d mV, raw %d)",
                         b.battery_mv / 1000, b.battery_mv % 1000, b.pin_mv, b.raw);
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
    ESP_LOGE(TAG, "Battery ADC setup failed");
    while (true) vTaskDelay(portMAX_DELAY);
#endif

    // The deep sleep ran on the internal RC: put the clock right first
    time_correct_after_sleep();

    if (USE_BATTERY) {
        check_battery();   // before Wi-Fi: may go straight back to sleep
    }

    // Wi-Fi name and password, family dates (from the userdata NVS partition)
    user_data_load();

#ifdef TEST_LOCAL_TIME
    time_use_test_clock(TEST_LOCAL_TIME);
#else
    // Wi-Fi only when the RTC has no valid time or a resync is due, and not on an
    // empty battery (Wi-Fi draws 300+ mA): then the own clock is good enough
    if (USE_BATTERY && battery_empty && time_is_valid()) {
        time_set_timezone();
    } else if (!time_sync_ensure()) {
        ESP_LOGE(TAG, "No valid time, screen not updated, retry in %d min", RETRY_SLEEP_MIN);
        if (on_usb) {
            stay_up_on_usb(time(NULL) + RETRY_SLEEP_MIN * 60);   // awake: USB log, flashing
        }
        deep_sleep_for(RETRY_SLEEP_MIN * 60);
    }
#endif

    // Woke before the planned update (the clock ran fast and the sync set it back):
    // sleep the rest, or the screen would show the day before. Not after a USB
    // plug-in: that one is meant to redraw at once.
    time_t now = time(NULL);
    bool usb_wake = esp_sleep_get_wakeup_causes() & (1UL << ESP_SLEEP_WAKEUP_EXT1);
    if (planned_update_at > 0 && now < planned_update_at && !usb_wake) {
        ESP_LOGW(TAG, "Woke %lld s before the update, sleeping until then",
                 (long long)(planned_update_at - now));
        deep_sleep_for(planned_update_at - now);   // planned_update_at stays set
    }
    planned_update_at = 0;

    // Before anything slow: the wake time by the own clock, to compare with the PC
    log_wake_time();

    xTaskCreate(display_task, "display", LVGL_TASK_STACK_SIZE, NULL, 5, NULL);
}
