 # Hebrew Calendar (ESP32-S3 + 7.5" 4-color e-paper)

  Goal: a Hebrew calendar shown on a Good Display 7.5" 4-color e-paper panel.

  ## Hardware
  - MCU: ESP32-S3, ESP-IDF v6.1 (install: `C:\esp-idf\.espressif\esp-idf-v6.1`). Boards: ESP32-S3-WROOM
  dev board (serial port COM9), Waveshare ESP32-S3-Zero and Seeed XIAO ESP32-S3 (the target,
  with a LiPo on its BAT pads; both native USB, own COM port). One build runs on all.
  - Panel: Good Display GDEM075F52, 800x480, Black/White/Yellow/Red. Controller JD79668 (not
  UC8179).
  - Pins: BUSY=1, RST=2, DC=3, CS=4, CLK=5, MOSI=6 (SPI2_HOST), same on all boards (Seeed XIAO
  ESP32-S3 pads D0-D5, one side). Battery voltage: 1M/1M divider + 100 nF on GPIO8 (D9);
  USB power detect: 5V pad -> 100k -> GPIO9 (D10) -> 200k -> GND (also the deep-sleep wake
  on plug-in). 43/44 = WROOM UART, keep free. XIAO = native USB (COM19): awake whenever
  USB is plugged in (USB detect), so flash / monitor directly; B+R only if the FW is broken.

  ## Panel facts that are easy to get wrong
  - BUSY is active LOW: LOW = busy, HIGH = ready.
  - Framebuffer is 2 bits per pixel, 4 pixels per byte, first pixel in bits 7..6 -> 96,000
  bytes per frame.
  - Color codes: Black=0, White=1, Yellow=2, Red=3 (white fill byte = 0x55).
  - Only full refresh (~15-25 s). Refresh = cmd 0x12 + data 0x00, then wait for BUSY.
  - Put the panel into deep sleep after every update (0x02/0x00, wait, 0x07/0xA5); re-init
  (reset + init sequence) before the next one.

  ## Code
  - `main/epaper_uc8179.c/.h`: working low-level driver (init, `epaper_display_raw`,
  `epaper_clear`, `epaper_sleep`, `epaper_set_pixel`). The file name is historical; the chip
  is a JD79668.
  - The hardware test this came from: `C:\Projects\esp_epaper\examples\esp32_wroom_4color`.

  ## Build
  From PowerShell: `. C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1` then
  `idf.py build` / `idf.py -p COM9 flash monitor`.

  ## Display / UI (shared with the simulator repo)
- `components/epaper_ui/` (ui/, epd/, esp32s3/) is a copy from the LVGL PC simulator
  (C:\work\hebrew_calendar_sim, GitHub Rokachy/hebrew_calendar_sim). Edit it there, then run
  `powershell -ExecutionPolicy Bypass -File C:\work\hebrew_calendar_sim\tools\sync_to_hw.ps1`.
  Never edit it here: the sync overwrites it.
- No PSRAM is used: the WROOM has none, the ESP32-S3-Zero's 2 MB stays off (not needed,
  and one build keeps running on both). No board has the 32.768 kHz crystal (could not be
  soldered to the XIAO): the RTC is set to the internal RC (`CONFIG_RTC_CLK_SRC_INT_RC`,
  ~0.2% off in deep sleep), corrected in software (see Clock / power). Keep large buffers in internal RAM, no full-screen RGB buffers. LVGL renders in
  ~38 KB RGB565 strips and packs them into a 96 KB 2bpp frame.
- UI size is `UI_HOR_RES`/`UI_VER_RES` in `ui_calendar.h`; `EPD_ROTATION` in
  `epd_lvgl_port.c` must match (0 = landscape 800x480, 90/270 = portrait). `main` =
  landscape design (0); tag `std_look_tag` = old portrait design (270).
- LVGL <-> panel: `main/epd_panel.c` fills an `epd_hw_ops_t` (init/show) passed to
  `epd_lvgl_port_init()`. Function pointers, so epaper_ui never links against main.
- LVGL 9.6 via component manager, configured in sdkconfig (no lv_conf.h): colour depth 16,
  BiDi on, ThorVG off, LVGL uses the ESP heap (CLIB malloc; the landscape UI needs
  ~80 KB, too much for a fixed 64 KB pool), examples/demos off. See sdkconfig.defaults.

## Clock / power
- `main/power_config.h`: POWER_BATTERY (00:30 only, sync every 30 days) or POWER_MAINS
  (sunset + 00:30, daily sync, no battery checks).
- `main/time_sync.c`: Israel TZ; Wi-Fi + SNTP only if the RTC time is invalid or a sync is
  due (TIME_RESYNC_DAYS; sooner while the calibration is new: 6 h, 1, 3, 7 days). Wi-Fi is
  deinitialised before LVGL.
- RC calibration: each sync measures internet time - own clock over the deep-sleep time
  since the last sync and refines `cal_ppb` (NVS namespace "clock", default nvs partition).
  `time_correct_after_sleep()` (first thing in app_main) moves the clock by slept x cal,
  `time_sleep_duration_us()` scales every deep-sleep timer. Tolerance: 30 min/month.
- `main/battery.c`: ADC (curve-fitting cali, matches a multimeter), LOW 3.55 V, EMPTY 3.40 V
  (last "charge me" screen, then 24 h voltage checks, no Wi-Fi), cleared above 3.80 V. The
  LiPo has no protection board: the cutoff is the only guard.
- `main/main.c` draws once (`lv_refr_now`), then deep sleeps until 00:30 (UPDATE_HOUR/MINUTE; early wake after a sync -> sleeps the
  rest, planned_update_at); no valid time ->
  screen untouched, retry in 15 min. On USB power it stays awake (no BUSY light sleep, USB
  log works) until unplugged / update due, then `deep_sleep_for(1)` to redraw (not
  esp_restart: RTC memory must survive).
- Private data (Wi-Fi name/password, family dates) lives in the `userdata` NVS partition
  (`partitions.csv`), image built from `user_data.csv` (gitignored, never commit it;
  template `user_data.example.csv`) and written by `idf.py flash` / `idf.py userdata-flash`,
  or without a build by `flash_user_data.bat [PORT]` (nvs_partition_gen + esptool).
  `main/user_data.c` reads it at boot and passes the family dates to the UI via
  `family_dates_set()` (the HW build defines FAMILY_DATES_RUNTIME, family.h is not synced).
