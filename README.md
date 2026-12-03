# Hebrew calendar on a 4-colour e-paper

> **Status: in development.** Everything on the screen is calculated from the
> date (no internet needed except to set the clock), except the daily study,
> which is still **sample data**, and the events column, which is still empty.

A weekly Hebrew calendar for the wall: an ESP32-S3 drives a Good Display
7.5" black/white/yellow/red e-paper panel through [LVGL](https://lvgl.io).

The screen (800x480, landscape) shows:

- **Top line:** today's Hebrew and Gregorian date
- **Left:** זמני היום (daily times) and לימוד יומי (today's daf, halacha and mishna)
- **Right:** the week Sunday–Shabbat with Hebrew and Gregorian dates, sunset,
  sunrise and events; today's row is highlighted in yellow
- **Bottom right:** כניסת / יציאת השבת in large digits, with the times for
  other cities below

The UI is designed and tested in a PC simulator:
[`hebrew_calendar_sim`](https://github.com/Rokachy/hebrew_calendar_sim).

## Hardware

| Part | Details |
|---|---|
| MCU | Seeed XIAO ESP32-S3, Waveshare ESP32-S3-Zero or ESP32-S3-WROOM dev board, same build (PSRAM not used) |
| Panel | Good Display GDEM075F52, 800x480, black/white/yellow/red, controller JD79668 |
| SPI (SPI2) | CLK 5, MOSI 6, CS 4 |
| Control | DC 3, RST 2, BUSY 1 (BUSY is active low) |
| Battery | 1S LiPo (~850 mAh, no protection board) on the XIAO's BAT pads, charged by the XIAO |
| Battery voltage | BAT+ → 1 MΩ → D9 (GPIO8) → 1 MΩ → GND, 100 nF from D9 to GND |
| USB power detect | 5V pad → 100 kΩ → D10 (GPIO9) → 200 kΩ → GND (4.5–5.1 V on USB → 3.0–3.4 V) |

On the XIAO the panel uses pads D0–D5 (GPIO 1–6), all on one side. No board has
the 32.768 kHz crystal, so the clock runs on the ESP32's internal RC oscillator
(see *Clock and sleep*).

The panel only supports a full refresh, which takes about 20 s. After every
update it goes into deep sleep and is re-initialised before the next one.

## Project layout

| Path | What |
|---|---|
| `main/main.c` | starts the LVGL task, builds the calendar screen |
| `main/epaper_uc8179.c/h` | low-level panel driver (the name is historical, the chip is a JD79668) |
| `main/epd_panel.c/h` | connects the driver to the LVGL port (init / show frame) |
| `main/time_sync.c/h` | keeps the clock set: Wi-Fi + internet time only when needed, RC clock calibration |
| `main/battery.c/h` | battery voltage (ADC) and USB power detection, thresholds |
| `main/power_config.h` | `POWER_BATTERY` or `POWER_MAINS`: how often it wakes and syncs |
| `main/user_data.c/h` | reads the private data (Wi-Fi, family dates) from the `userdata` NVS partition at boot |
| `user_data.csv` | your Wi-Fi name, password and family dates – **not in git**, copy it from `user_data.example.csv` |
| `flash_user_data.bat` | writes `user_data.csv` to the board without a build (run after every change) |
| `partitions.csv` | app 1.5 MB + the 16 KB `userdata` NVS partition |
| `components/epaper_ui/` | **copied from the simulator repo** – the calendar UI, fonts, colour palette, the calendar calculations (`cal/`) and the LVGL display port |
| `sdkconfig.defaults` | ESP32-S3 and LVGL settings |

Do not edit `components/epaper_ui/` here. Change the simulator, then copy it over:

```powershell
powershell -ExecutionPolicy Bypass -File C:\work\hebrew_calendar_sim\tools\sync_to_hw.ps1
```

### What is calculated

All in `components/epaper_ui/cal/`, from today's date and the fixed settings in
`cal/location.c` (Tel Aviv, plus Jerusalem, Haifa and Beer Sheva):

- Hebrew dates (incl. leap years), month names, Hebrew numerals
- Sunrise (visible, over the eastern hills) and sunset (sea level)
- זמני היום, with the definitions of the family's printed calendar
  (see `cal/zmanim.h`)
- כניסת השבת: sunset minus the city's minutes (22 / 40 / 30 / 20), rounded down;
  יציאת השבת: sun 8.5 degrees below the horizon, rounded up
- Holidays, ראש חודש and fasts (Israel), פרשת השבוע (Israel), daf yomi
- Family dates from `user_data.csv` (keys `fam0`, `fam1`, ...: `month day text`, see
  `user_data.example.csv`); the simulator uses its own `src/cal/family.h` instead

The simulator repo has tests that check these against Hebcal and the printed calendar.

### How the display works

LVGL draws the screen in small 16-bit strips (~38 KB). Each strip is converted
to the panel's 4 colours and packed into a 96 KB frame (2 bits per pixel), which
is sent to the panel once per update. Everything fits in internal RAM, so no
PSRAM is needed. LVGL itself allocates from the ESP heap (the UI needs about 80 KB).

### Clock and sleep

1. At boot the ESP32 checks its internal clock (RTC), which keeps running in deep sleep.
2. Only if the time is not valid (first start, power loss) or a sync is due, it
   connects to Wi-Fi, gets the time from `pool.ntp.org` (or Google / Cloudflare) and
   turns Wi-Fi off again. On battery a sync is due every 30 days, on mains every day.
3. It draws the screen for today (Israel time, summer time included), then goes
   into deep sleep until 00:30 (on mains power also until sunset). Half an hour after
   midnight leaves room for clock drift; a wake that turns out early (the sync set the
   clock back) sleeps the rest instead of showing the day before.
4. Without a valid time (e.g. no Wi-Fi after a power loss) it leaves the screen
   as it is and tries again after 15 minutes.

**Clock calibration.** In deep sleep the clock runs on the internal RC oscillator,
which is off by up to ~0.2% (a few minutes a day). The error is mostly constant for
a board, so it is measured and corrected:

- Every sync first compares the internet time with the ESP32's own time, divides
  the difference by the time spent in deep sleep since the last sync, and refines a
  correction (in ppb). It is kept in NVS, so it survives a power loss.
- After each deep sleep the clock is moved by (time slept × correction), and each
  sleep is lengthened or shortened by the same factor, so the wake lands on 00:30.
- After the first power-on the syncs come sooner (6 h, 1, 3 and 7 days) until the
  correction has settled, then every 30 days. Target: under 30 minutes per month.

The bottom line on the screen shows `drift +0.4s/24.0h (+12s/30d)` (what the
correction missed at the last sync) and `cal +2083ppm` (the correction).

### Battery

At each wake, before Wi-Fi and the panel, the battery voltage is read (checked
against a multimeter: same value to 0.01 V) and shown in the bottom line, e.g. `4.12V`.

| Battery | What happens |
|---|---|
| below 3.55 V | `BATTERY LOW` in the bottom line (about 1 month left) |
| below 3.40 V | one last screen with `BATTERY EMPTY - CHARGE ME`, no Wi-Fi; then it only wakes every 24 h to read the voltage, until it is charged |
| above 3.80 V | LOW / EMPTY are cleared again |

The LiPo has no protection board, so this cutoff is its only guard against deep
discharge. On USB power (charger plugged in) the chip wakes up, shows `charging`
or `full`, and stays awake (the USB log keeps working) until it is unplugged or
the next update is due; unplugging redraws the screen without it.

Estimated use: about 1–1.5 mAh a day (mostly deep sleep and the LiPo's own
self-discharge), so roughly 1.5–2 years on a full charge.

## Build and flash

ESP-IDF v6.1. LVGL 9.6 is downloaded automatically by the component manager.

First create your private data (once), then `idf.py reconfigure` so the build picks it up:

```powershell
copy user_data.example.csv user_data.csv   # then edit Wi-Fi name, password and family dates
```

```powershell
. C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1
idf.py build
idf.py -p COM9 flash monitor
```

`idf.py flash` also writes `user_data.csv` to the `userdata` partition. To change only
the data later (no build needed): `flash_user_data.bat [PORT]` (default COM9).

COM9 is the WROOM dev board; the XIAO and the ESP32-S3-Zero use their native USB and
get their own COM port (the XIAO: COM19 here). Plugging in USB wakes the XIAO and it
stays awake while on USB, so it can be flashed and its log read at any time. (Only if
the firmware does not run: hold BOOT (B), press RESET (R), release BOOT, then flash.)

Test switches at the top of `main/main.c`: `TEST_BATTERY` (log the battery voltage
every 2 s, no screen), `TEST_LOCAL_TIME` (start the clock at a fixed time, no Wi-Fi),
`TEST_SLEEP_SECONDS` (wake every N seconds for a drift test). All off for normal use.

The first screen appears about 20–25 s after boot.

## Designs

`main` has the current landscape design. Earlier designs are kept as tags:

| Tag | Design |
|---|---|
| `wroom_tag` | current design, tested on the ESP32-S3-WROOM with the GPIO 7-12 wiring |
| `new_look_tag` | first version of the landscape design |
| `std_look_tag` | the earlier portrait design |

## Still to do

- Measure the deep-sleep current on the XIAO (decides how long the battery lasts)
- Check the clock calibration over a few weeks (`drift` / `cal` in the bottom line)

## Licence

GPL-3.0, see `LICENSE`.
