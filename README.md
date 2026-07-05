# Aetherworks No. 1

A smartwatch-style round-display environmental sensor badge, built on an ESP32-S3 with a 1.28" GC9A01 round TFT. Shows time, date, temperature, humidity, and barometric pressure on a circular watch-face UI, with a 4-LED progress indicator that steps through 15-second quarters of the minute. Wi-Fi credentials, timezone, and pressure calibration are all configured over a self-hosted captive portal, so the device ships with no network credentials or location baked in and can be handed to anyone to set up on their own network, in their own timezone.

## Features

- **Round watch-face UI** — central HH:MM clock, MM/DD/YYYY date line, and an outer minute-progress ring drawn on a 240x240 GC9A01 display. Only the initial draw and the setup→face transition do a full-screen clear; per-minute updates redraw in place with no flicker, and are torn-free (ring, clock, and date always render from a single shared time snapshot).
- **Works fully offline** — if Wi-Fi/NTP time was never available (or the network is currently unreachable), the device falls back to a free-running clock based on time since boot rather than going blank. The watch face, outer ring, and LED activity ring all keep animating off that fallback clock, and the sensor gauges are unaffected either way (they never depended on the network). Once Wi-Fi/NTP does succeed, it seamlessly switches to the real time on the next per-minute update.
- **Environmental sensing**, refreshed once per minute and shown as three color-coded mini gauge rings:
  - **Temperature** (°F) from an AHT20/AHT21-class sensor (AHTx0)
  - **Humidity** (%) from the same sensor, with a fixed calibration offset applied (tuned against a reference meter)
  - **Barometric pressure** (mb) from a BMP280, calibrated once at boot against a live reading from the National Weather Service for accuracy (see below) — no API key required
- **LED progress indicator** — mirrors the outer ring's concept across 4 LEDs: whichever 15-second quarter of the minute is current blinks, already-elapsed quarters stay solid on, and quarters yet to come stay off. Resets to just the first LED blinking at the top of each minute.
- **Self-service Wi-Fi + location provisioning**:
  - On every boot, the device broadcasts its own Wi-Fi access point for 5 minutes
  - Connecting to that AP triggers an automatic captive-portal page (DNS spoofing + catch-all HTTP handler) with a form for: Wi-Fi SSID/password, time zone (dropdown of common US zones with automatic DST, or a custom POSIX TZ string for anywhere else), and an optional ZIP code for pressure calibration
  - Submitted values are saved to flash (NVS) and used immediately and on all future boots — no source changes or reflashing needed to move the device to a new network, timezone, or location
  - The on-screen "Wi-Fi Setup" instructions only show for 1 minute — after that the device shows the normal watch face regardless of connection state (with sensor gauges populated; clock/date/ring fill in once Wi-Fi and time sync succeed)
  - Each device advertises a unique, MAC-derived AP SSID and network hostname, so multiple units are distinguishable on a network
- **Automatic DST-aware time sync** via `pool.ntp.org` and a POSIX TZ string (`configTzTime`), so the clock adjusts for daylight saving automatically without any code changes — defaults to US Central time if never explicitly configured via the portal

## Wi-Fi Reliability Notes

ESP32's concurrent AP+STA mode shares a single radio between the provisioning AP and any station connection, which surfaced a few real issues worth knowing about:

- **The AP only attempts a station reconnect briefly, and cancels cleanly on failure.** At boot, the device tries the last-saved network for up to 5 seconds; if that fails, it explicitly cancels the attempt (`WiFi.disconnect()`) instead of leaving the radio to keep scanning in the background. A lingering scan/connect attempt for an unreachable network (e.g. one that's out of range or on a different Wi-Fi channel than the AP) was found to intermittently break *other* devices trying to join the setup AP at the same time — manifesting as spurious "invalid password" or generic connection failures that had nothing to do with the client's actual credentials.
- **Background reconnect retries (every 30s) are paused while the setup AP is active**, for the same reason, resuming only once the 5-minute AP window closes.
- **The AP runs on channel 11** rather than the default channel 1, since 1 is one of the most commonly used 2.4GHz channels and tends to be congested in dense environments.
- **Transmit power is explicitly set to max** (`WIFI_POWER_19_5dBm`) — in practice this made little difference on its own, since the ESP32 default is already close to max, but it rules out any implicit throttling.
- **The AP's DHCP pool allows up to 8 concurrent clients** (raised from the default of 4) to give multiple devices trying to join during setup enough headroom.

If a saved network genuinely can't be reached on the AP's channel, the device won't connect via Wi-Fi until the network becomes reachable or is reconfigured — this is an inherent limitation of ESP32's single-radio AP+STA mode, not something fixable purely in software without accepting other tradeoffs (an earlier attempt to auto-detect and match the target network's channel via a pre-connection scan was tried and reverted — it introduced worse regressions: AP instability and, separately, multi-minute delays before the AP would even start).

## Pressure Calibration

The BMP280 only measures local station pressure, not the sea-level-adjusted "barometric pressure" people expect from a weather readout, and raw sensor readings can also carry their own calibration bias. Rather than build a wiring-in of a fixed sea-level constant, the device corrects both at once with a **one-shot calibration at boot**:

1. ZIP code → latitude/longitude via `api.zippopotam.us` (free, no key)
2. Lat/lon → nearest NWS observation station via `api.weather.gov/points/{lat},{lon}` → `.../stations`
3. That station's latest observation → live sea-level pressure

The difference between that live reading and the sensor's raw reading at that moment becomes a fixed additive offset, applied to every subsequent reading for the rest of that boot session. This is deliberately a single snapshot, not a live feed — it won't track pressure changes from weather moving through over the course of the day, only the initial "did I calibrate against something real" step. If no ZIP is configured, or any step of the chain fails, calibration is skipped gracefully and the raw (uncalibrated) reading is shown instead.

The NWS station list response can be 50-100+ KB — too large to safely parse or even buffer whole in this device's RAM — so it's scanned incrementally, chunk-by-chunk, for the first (nearest) station's identifier rather than parsed as a JSON tree.

## Hardware

- **MCU**: ESP32-S3 (DevKitM-1 or compatible; this build targets a 4MB flash / 2MB PSRAM variant)
- **Display**: 1.28" round GC9A01A TFT, 240x240, SPI
- **Sensors**: AHTx0 (temperature/humidity) and BMP280 (pressure), both I2C
- **4x status LEDs**

## Wiring / Pinout

| Signal | GPIO | Notes |
|---|---|---|
| TFT_CS | 12 | SPI chip select |
| TFT_DC | 11 | Data/command |
| TFT_RST | 10 | Reset |
| TFT_MOSI | 9 | SPI data (bit-banged in `Adafruit_GC9A01A`, not hardware SPI pins) |
| TFT_SCLK | 8 | SPI clock |
| TFT_BL | 13 | Backlight, driven HIGH at boot |
| I2C_SDA | 7 | Shared bus for AHTx0 + BMP280 |
| I2C_SCL | 6 | Shared bus for AHTx0 + BMP280 |
| LED1 | 5 | Progress LED for seconds 0–14 of each minute (see Features above) |
| LED2 | 4 | Progress LED for seconds 15–29 |
| LED3 | 3 | Progress LED for seconds 30–44 |
| LED4 | 2 | Progress LED for seconds 45–59 |

I2C addresses: AHTx0 uses its library default; BMP280 is initialized at `0x77`.

> Note: TFT_BL was moved off GPIO3 to GPIO13 during development — GPIO3 is also `LED3`, and driving both from the same pin caused the backlight to blink along with the LED.

## Wi-Fi + Setup Portal Flow

1. Power on. The device loads any Wi-Fi credentials, timezone, and ZIP code previously saved to flash.
2. It starts an access point named `AP-AetherworksNo1-XXYYZZ` (last 3 bytes of the chip's MAC, password `password`, channel 11) for 5 minutes, and briefly (up to 5 seconds) attempts to reconnect to the last-saved network, explicitly canceling that attempt if it doesn't succeed so the AP stays stable for other devices trying to join.
3. Join that AP from a phone or laptop — a setup page should open automatically (captive portal); if not, browse to `http://192.168.4.1`.
4. Fill in the network SSID/password, select a time zone (or enter a custom POSIX TZ string), and optionally a ZIP code for pressure calibration, then submit. The device saves everything and attempts to connect immediately.
5. The AP shuts off automatically after 5 minutes regardless of connection state. The on-screen setup instructions specifically only show for the first 1 minute — the watch face takes over after that either way (using the offline fallback clock if Wi-Fi/time still isn't available yet).
6. On all subsequent boots, the device connects and calibrates using the saved values automatically. If the initial quick reconnect at boot doesn't succeed, a background retry runs every 30 seconds once the setup AP window has closed. The setup AP itself still reappears for the first 5 minutes of every boot in case reconfiguration is needed later.

The device's network hostname is `AetherworksNo1-XXYYZZ` (same MAC-derived suffix as the AP name).

## Firmware / Build

Built with [PlatformIO](https://platformio.org/), Arduino framework.

**Key `platformio.ini` settings** (required for this specific 4MB-flash board variant):
```ini
board_upload.flash_size = 4MB
board_build.partitions = default.csv
build_flags = -D ARDUINO_USB_CDC_ON_BOOT=1
```

**Dependencies** (see `platformio.ini` for exact versions):
- Adafruit GFX Library
- Adafruit GC9A01A
- Adafruit AHTX0
- Adafruit BMP280 Library
- ArduinoJson (parsing the geocoding/NWS API responses)
- WebServer, DNSServer, Preferences, HTTPClient, WiFiClientSecure, WiFi (bundled with the ESP32 Arduino core)

Build and upload:
```sh
pio run -t upload
```

> **Known quirk**: this ESP32-S3's native USB-Serial/JTAG controller can get stuck in a persistent bootloader/download state that a software reset (what `pio upload` issues) does not clear. If the device doesn't seem to boot after flashing (no display activity, no AP), physically unplug and replug the USB cable to fully power-cycle it.


**Resources**
Not sure if original creator or not but I started with the project and code from Huy Vector - https://www.huyvector.org/clocks/3d-cyber-clock