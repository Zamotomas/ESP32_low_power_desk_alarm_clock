
# ESP32 PCF8563 Low-Power Alarm Clock

Featuring an ESP32 30-pin, PCF8563 RTC, SSD1306 OLED display, and DHT22 sensor. Includes on-demand display, 10-second timeout, randomized melodies, daily NTP synchronization with retry logic, time zone determination via IP with a fallback option, 5V solar charging for an 18650 battery, and state management kept in RAM to avoid flash memory writes.

## Features

- **On-demand OLED display:** Stays off during idle periods and turns on for 10 seconds when requested, showing time, temperature, humidity, and alarm state.
- **RTC-backed timekeeping:** Uses the PCF8563 module over I2C (`0x51`) to preserve time across power loss and wakeups.
- **Modular buzzer melodies:** Loads tone sequences from individual header files under `melodies/` and picks one at random for up to 30 seconds (or until stopped by button).
- **Daily NTP sync with backoff retries:** Runs once per day at `00:02` with retries (1 min, 1 min, 5x every 5 min, 10x every 30 min), then turns Wi-Fi off and falls back to the RTC clock if offline.
- **IP time zone with fallback:** Attempts to resolve the time zone offset via IP lookup with retries, keeping a compiled POSIX fallback if unavailable.
- **RAM-only state:** Stores alarm settings, sync/alarm day markers, and cached sensor values in `RTC_DATA_ATTR` memory to avoid flash wear.
- **Dual-core tasking & sleep:** Reads the RTC first for fast initial rendering, offloads DHT22 sampling to Core 0 on alternating wakeups, and returns to deep sleep.
- **Solar & Li-ion power path:** Designed around a TP4056 18650 charger/boost module fed by a 5V solar panel.

## Repository Structure

```text
esp32-pcf8563-clock/
├── esp32-pcf8563-clock.ino
├── README.md
└── melodies/
    ├── melody_01.h
    └── melodies_registry.h

```

## Hardware & Pinout

| Component | ESP32 30-Pin Connection | Notes |
| --- | --- | --- |
| SSD1306 OLED (128x64, I2C) | `GPIO21` (SDA), `GPIO22` (SCL), `3.3V`, `GND` | Default address `0x3C`; bus clocked at 400 kHz |
| PCF8563 RTC | `GPIO21` (SDA), `GPIO22` (SCL), `3.3V`, `GND` | Address `0x51`; add a 10 kΩ pull-up to `3.3V` if wiring `INT` |
| DHT22 / AM2302 | `GPIO4` (DATA), `3.3V` (or module VCC), `GND` | Sampled on demand rather than continuously |
| Passive Buzzer | `GPIO26` | Driven with tone/PWM for melodies |
| Button: View (10 s) | `GPIO33` to `GND` (`INPUT_PULLUP`) | RTC `ext1` wake source |
| Button: Alarm ON/OFF / Stop | `GPIO32` to `GND` (`INPUT_PULLUP`) | RTC `ext1` wake and alarm stop pin |
| Button: Menu | `GPIO27` to `GND` (`INPUT_PULLUP`) | Enters/exits RAM alarm editor |
| Button: Plus | `GPIO14` to `GND` (`INPUT_PULLUP`) | Increments hour/minute in menu |
| Button: OK | `GPIO13` to `GND` (`INPUT_PULLUP`) | Advances field and saves to RTC RAM |

## Power Notes

* Verify the TP4056 boost output voltage with a multimeter before connecting the ESP32.
* If paralleling two 18650 cells, match capacity, age, chemistry, and resting voltage closely before joining them.
* Connect the 5V solar panel to the charger input rather than directly to the cells or MCU.
* Because state lives in `RTC_DATA_ATTR` RAM, removing battery power completely resets alarm settings and last-sync markers.

## Software Setup

1. Install the ESP32 board support package in Arduino IDE.
2. Install from Library Manager:
* `Adafruit SSD1306` (and `Adafruit GFX Library`)
* `DHT sensor library` (and `Adafruit Unified Sensor`)


3. Install `PCF8563_Library`[link to Library](https://github.com/lewisxhe/PCF8563_Library/releases) (`lewisxhe/PCF8563_Library`) via **Sketch -> Include Library -> Add .ZIP Library...**.
4. Set `WIFI_SSID`, `WIFI_PASS`, and `TZ_FALLBACK_POSIX` in `esp32-pcf8563-clock.ino`.
5. Add or remove melody headers in `melodies/` and update `melodies/melodies_registry.h`(opcional).
6. Select your ESP32 board and upload `esp32-pcf8563-clock.ino`.

```

```