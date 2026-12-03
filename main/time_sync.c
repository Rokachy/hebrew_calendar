#include "time_sync.h"

#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "user_data.h"

static const char *TAG = "TIME";

// Israel: UTC+2, summer time from the Friday before the last Sunday of March
// 02:00 to the last Sunday of October 02:00
#define TZ_ISRAEL         "IST-2IDT,M3.4.4/26,M10.5.0"
// Three servers (CONFIG_LWIP_SNTP_MAX_SERVERS=3): if one is down, another answers
#define NTP_SERVER_COUNT  3
#define NTP_SERVERS       { "pool.ntp.org", "time.google.com", "time.cloudflare.com" }
#define TIME_VALID_AFTER  1704067200   // 2024-01-01 00:00 UTC
#define WIFI_TIMEOUT_MS   20000
#define WIFI_MAX_RETRY    5
#define SNTP_TIMEOUT_MS   30000

/*
 * Clock calibration. The RTC runs from the internal RC oscillator in deep sleep.
 * ESP-IDF measures its frequency while awake, but in deep sleep it runs at a
 * slightly different speed: the clock is off by up to ~0.2% (minutes per day).
 * That error is mostly constant for a board, so it is measured at every internet
 * sync (internet time - own clock, over the deep sleep since the last sync) and kept
 * in NVS as a correction in ppb (parts per billion; + = the clock runs slow):
 *  - after each deep sleep the clock is moved by (time slept x correction),
 *  - each sleep is shortened / lengthened by the same factor, so the wake lands
 *    on the right real time (00:30).
 * After power-on the syncs come quickly (CAL_RAMP_HOURS) until a few
 * measurements are in, then every TIME_RESYNC_DAYS days, each one refining it.
 */
#define NVS_CLOCK_NS         "clock"
#define CAL_MIN_INTERVAL_S   (3 * 3600)    // shorter: NTP jitter is too large a part
#define CAL_MAX_PPB          10000000      // 1%: anything larger is a bad measurement
static const uint16_t CAL_RAMP_HOURS[] = { 6, 24, 3 * 24, 7 * 24 };
#define CAL_RAMP_STEPS       (sizeof(CAL_RAMP_HOURS) / sizeof(CAL_RAMP_HOURS[0]))

// Kept in RTC memory: survives deep sleep (not a power loss)
static RTC_DATA_ATTR time_t last_sync;          // internet time when the clock was last set
static RTC_DATA_ATTR int64_t sleep_entry_us;    // own clock when the last deep sleep began; 0 = none
// Deep sleep since the clock was last set: only then the RC runs the clock (awake,
// e.g. on USB power, the crystal does), so the drift is measured against this
static RTC_DATA_ATTR int64_t slept_since_sync_us;

// Calibration: a copy of NVS, loaded once after power-on
static RTC_DATA_ATTR bool cal_loaded;
static RTC_DATA_ATTR int32_t cal_ppb;
static RTC_DATA_ATTR uint8_t cal_count;         // measurements so far (ramp step)

// Statistics, also in RTC memory
static RTC_DATA_ATTR uint32_t ntp_tries;        // every attempt to get internet time
static RTC_DATA_ATTR uint32_t ntp_ok;           // attempts that got an answer
static RTC_DATA_ATTR bool drift_valid;
static RTC_DATA_ATTR int64_t drift_us;          // internet time - own clock, last measurement
static RTC_DATA_ATTR int32_t drift_hours_x10;   // ... over this many hours since the clock was set

// A sync in progress: our own clock reading just before asking, and the steady
// microsecond timer at that moment (not affected by setting the clock)
static bool setting_clock, own_clock_valid;
static int64_t own_clock_us_at_start, timer_us_at_start;
static SemaphoreHandle_t measured_sem;

static EventGroupHandle_t wifi_events;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
static int wifi_retries;

void time_set_timezone(void) {
    setenv("TZ", TZ_ISRAEL, 1);
    tzset();
}

/** Time between internet syncs: short while the calibration is new, then TIME_RESYNC_DAYS */
static time_t resync_interval_s(void) {
    time_t full = (time_t)TIME_RESYNC_DAYS * 24 * 3600;
    time_t ramp = cal_count < CAL_RAMP_STEPS ? (time_t)CAL_RAMP_HOURS[cal_count] * 3600 : full;
    return ramp < full ? ramp : full;
}

bool time_is_valid(void) {
    return time(NULL) > TIME_VALID_AFTER;
}

static int64_t timeval_us(const struct timeval *tv) {
    return (int64_t)tv->tv_sec * 1000000 + tv->tv_usec;
}

static int64_t clock_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return timeval_us(&tv);
}

/** The default NVS partition (Wi-Fi calibration, clock correction) */
static void default_nvs_init(void) {
    static bool done;
    if (done) return;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    done = true;
}

static void load_calibration(void) {
    if (cal_loaded) return;
    cal_loaded = true;
    default_nvs_init();
    nvs_handle_t h;
    if (nvs_open(NVS_CLOCK_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "cal_ppb", &cal_ppb);
        nvs_get_u8(h, "cal_n", &cal_count);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Clock correction %+ld ppb (%u measurements)", (long)cal_ppb, cal_count);
}

static void save_calibration(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_CLOCK_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "cal_ppb", cal_ppb);
        nvs_set_u8(h, "cal_n", cal_count);
        nvs_commit(h);
        nvs_close(h);
    }
}

/** The clock was `drift` us off after `interval_s` of deep sleep (old correction applied): refine it */
static void update_calibration(int64_t drift, int64_t interval_s) {
    if (interval_s < CAL_MIN_INTERVAL_S) {
        ESP_LOGI(TAG, "Calibration: only %lld s of deep sleep since the last sync, not used",
                 (long long)interval_s);
        return;
    }
    int64_t residual = drift * 1000 / interval_s;   // us per s x 1000 = ppb
    int64_t updated = (int64_t)cal_ppb + residual;
    if (llabs(residual) > CAL_MAX_PPB || llabs(updated) > CAL_MAX_PPB) {
        ESP_LOGW(TAG, "Calibration: %+lld ppb is not plausible, not used", (long long)residual);
        return;
    }
    cal_ppb = (int32_t)updated;
    if (cal_count < 255) cal_count++;
    save_calibration();
    ESP_LOGI(TAG, "Calibration: %+lld ms in %lld h of sleep -> correction %+ld ppb (%+ld s/day), measurement %u",
             (long long)(drift / 1000), (long long)(interval_s / 3600), (long)cal_ppb,
             (long)((int64_t)cal_ppb * 86400 / 1000000000), cal_count);
}

void time_correct_after_sleep(void) {
    load_calibration();
    int64_t entry = sleep_entry_us;
    sleep_entry_us = 0;
    if (entry == 0 || !time_is_valid()) return;
    int64_t now = clock_now_us();
    int64_t slept = now - entry;
    if (slept <= 0) return;
    slept_since_sync_us += slept;
    int64_t corr = (int64_t)((double)slept * cal_ppb * 1e-9);
    struct timeval tv = { .tv_sec = (time_t)((now + corr) / 1000000),
                          .tv_usec = (suseconds_t)((now + corr) % 1000000) };
    settimeofday(&tv, NULL);
    ESP_LOGI(TAG, "Slept %lld s, clock corrected by %+lld ms", (long long)(slept / 1000000),
             (long long)(corr / 1000));
}

uint64_t time_sleep_duration_us(uint64_t real_us) {
    sleep_entry_us = clock_now_us();
    return (uint64_t)((double)real_us / (1.0 + cal_ppb * 1e-9));
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (wifi_retries++ < WIFI_MAX_RETRY) {
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_events, WIFI_CONNECTED_BIT);
    }
}

/**
 * Called by ESP-IDF right after it has set the clock to the internet time `tv`.
 * Compare with what our own clock would show now (the drift since the clock was
 * last set). Setting: refine the calibration with it. Only measuring: put our own
 * time back, so the calendar keeps running on the ESP32's clock.
 */
static void ntp_received(struct timeval *tv) {
    int64_t own_us = own_clock_us_at_start + (esp_timer_get_time() - timer_us_at_start);
    if (own_clock_valid && last_sync != 0) {
        drift_us = timeval_us(tv) - own_us;
        int64_t interval_s = own_us / 1000000 - last_sync;
        drift_hours_x10 = (int32_t)(interval_s * 10 / 3600);
        drift_valid = true;
        if (setting_clock) update_calibration(drift_us, slept_since_sync_us / 1000000);
    }
    if (setting_clock) {
        last_sync = tv->tv_sec;
        slept_since_sync_us = 0;
    } else {
        struct timeval own = { .tv_sec = (time_t)(own_us / 1000000), .tv_usec = (suseconds_t)(own_us % 1000000) };
        settimeofday(&own, NULL);
    }
    if (measured_sem) xSemaphoreGive(measured_sem);
}

/**
 * Connect and get the time over NTP, then switch Wi-Fi off again.
 * set_clock: true = set the clock from the internet; false = only measure the
 * difference to our own clock (drift statistics), the clock is left as it was.
 */
static bool sync_over_wifi(bool set_clock) {
    if (user_wifi_ssid()[0] == '\0') {
        ESP_LOGE(TAG, "No Wi-Fi name in the user data (user_data.csv)");
        return false;
    }

    default_nvs_init();   // Wi-Fi keeps its calibration in NVS

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    // The password stays in the userdata partition only, no copy in the default NVS
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    wifi_events = xEventGroupCreate();
    wifi_retries = 0;
    esp_event_handler_instance_t wifi_handler, ip_handler;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, &wifi_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, &ip_handler));

    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, user_wifi_ssid(), sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, user_wifi_password(), sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\"...", user_wifi_ssid());
    EventBits_t bits = xEventGroupWaitBits(wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(WIFI_TIMEOUT_MS));
    bool synced = false;
    ntp_tries++;
    if (bits & WIFI_CONNECTED_BIT) {
        esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(NTP_SERVER_COUNT, NTP_SERVERS);
        sntp_cfg.sync_cb = ntp_received;
        measured_sem = xSemaphoreCreateBinary();
        setting_clock = set_clock;
        own_clock_valid = time_is_valid();
        own_clock_us_at_start = clock_now_us();
        timer_us_at_start = esp_timer_get_time();
        esp_netif_sntp_init(&sntp_cfg);
        if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(SNTP_TIMEOUT_MS)) == ESP_OK) {
            ntp_ok++;
            synced = true;
            // ntp_received runs right after the wait is released: let it finish
            xSemaphoreTake(measured_sem, pdMS_TO_TICKS(1000));
        } else {
            ESP_LOGW(TAG, "No answer from the time servers (NTP, UDP port 123 - blocked on this network?)");
        }
        esp_netif_sntp_deinit();
        SemaphoreHandle_t sem = measured_sem;
        measured_sem = NULL;
        vSemaphoreDelete(sem);
    } else {
        ESP_LOGW(TAG, "Wi-Fi connection failed");
    }

    // Wi-Fi off: frees its RAM before LVGL builds the screen
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler);
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_netif_destroy_default_wifi(netif);
    esp_event_loop_delete_default();
    vEventGroupDelete(wifi_events);
    return synced;
}

bool time_sync_ensure(void) {
    // The TZ setting is not kept across deep sleep, set it on every boot
    time_set_timezone();
    load_calibration();

    time_t now = time(NULL);
    // An hour of slack: the wakes are at the same times every day, so with exactly
    // N days a sync at 00:30:05 would not be due at 00:30:00 N days later
    bool due = !time_is_valid() || last_sync == 0 || now - last_sync > resync_interval_s() - 3600;
    if (!due) {
        ESP_LOGI(TAG, "RTC time is valid, no Wi-Fi needed");
    } else if (sync_over_wifi(true)) {
        ESP_LOGI(TAG, "Time synced over NTP");
    } else if (time_is_valid()) {
        ESP_LOGW(TAG, "Sync failed, keeping the RTC time");
    }

    if (time_is_valid()) {
        char buf[32];
        struct tm local;
        now = time(NULL);
        localtime_r(&now, &local);
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &local);
        ESP_LOGI(TAG, "Local time: %s", buf);
        return true;
    }
    return false;
}

bool time_use_test_clock(int year, int month, int day, int hour, int minute) {
    setenv("TZ", TZ_ISRAEL, 1);
    tzset();

    if (!time_is_valid()) {
        struct tm local = {
            .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day,
            .tm_hour = hour, .tm_min = minute, .tm_isdst = -1,
        };
        struct timeval tv = { .tv_sec = mktime(&local), .tv_usec = 0 };
        settimeofday(&tv, NULL);
        ESP_LOGW(TAG, "TEST clock set, no Wi-Fi");
    }

    char buf[32];
    struct tm local;
    time_t now = time(NULL);
    localtime_r(&now, &local);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &local);
    ESP_LOGI(TAG, "Local time: %s (TEST clock)", buf);
    return true;
}

bool time_sync_measure_drift(void) {
    if (!time_is_valid() || last_sync == 0 || time(NULL) - last_sync < 60) {
        return false;   // the clock was just set: nothing to measure yet
    }
    if (!sync_over_wifi(false) || !drift_valid) {
        ESP_LOGW(TAG, "Drift: no internet time");
        return false;
    }
    int64_t hours_x10 = drift_hours_x10;
    int64_t ppm = hours_x10 > 0 ? drift_us * 10 / (hours_x10 * 3600) : 0;
    ESP_LOGI(TAG, "Drift: %+lld ms after %lld.%lld h since the clock was set (%+lld ppm, %+lld s per 30 days)",
             (long long)(drift_us / 1000), (long long)(hours_x10 / 10), (long long)(hours_x10 % 10),
             (long long)ppm, (long long)(ppm * 30 * 24 * 3600 / 1000000));
    return true;
}

void time_sync_get_stats(time_stats_t *st) {
    st->tries = ntp_tries;
    st->ok = ntp_ok;
    st->drift_valid = drift_valid;
    st->drift_ms = drift_valid ? (int32_t)(drift_us / 1000) : 0;
    st->hours_x10 = drift_valid ? drift_hours_x10 : 0;
    st->cal_ppb = cal_ppb;
    st->cal_count = cal_count;
}
