# ESP32-C6 Touch LCD — Music Assistant Controller

![ESP32-C6 Music Assistant Controller](assets/banner.jpg)

*Photos of the running controller.*

An ESPHome firmware for the **Waveshare ESP32-C6-Touch-LCD-1.47-M** that turns the little 320×172 touch display into a Music Assistant remote.

## Features

- **Now playing** title and artist on the main screen
- **Transport controls** — previous, play/pause, next
- **Volume slider** wired to Home Assistant
- **For You** section — picks from Music Assistant's *Made For You* row
- **Podcasts** section — latest episodes, first 6 items, two pages of 3 cards
- **Swipe** left/right to change card pages; **tap** a card to play it
- **Shared artwork cache** — one JPEGDEC decoder, one HTTP client, and 12 fixed 40×40 RGB565 buffers for both sections
- **OLED-style UI** — black background, matte cards, cyan accents, icon buttons
- **Idle screen behavior** — backlight dims after 30 s, turns off after 2 minutes; touch wakes it without triggering a control

## Hardware

| Item | Detail |
| --- | --- |
| Board | Waveshare ESP32-C6-Touch-LCD-1.47-M |
| MCU | ESP32-C6FH8, 8 MB flash, no PSRAM |
| Display | 320×172 LCD, configured as ILI9488 via SPI |
| Touch | AXS5106L capacitive touch controller |
| Target media player | `media_player.home_sendspins` (change in substitutions) |

Note: the board's power and charge LEDs are hardware-wired (VSYS and ETA6098 `STAT`) and cannot be controlled from firmware.

## How it works

- Recommendations come directly from the Music Assistant HTTP API:
  - `music/recommendations` returns rows
  - `music/recommendations/items` returns items for **Made For You** and **Latest podcast episodes**
- Podcast episodes are a large response (~121 KB for 35 items); `music_picks.h` streams the JSON through a custom ArduinoJson reader and stops after the first 6 items.
- `art_cache.h` downloads and decodes thumbnails in a background task into static 40×40 RGB565 buffers, then updates the LVGL image sources on the main loop.
- Picks are cached until **Refresh** is pressed; switching sections and pages does not refetch.

## Setup

1. Copy the secrets template and fill in your credentials:

   ```bash
   cp secrets.yaml.example secrets.yaml
   ```

   ```yaml
   wifi_ssid: "your-wifi-ssid"
   wifi_password: "your-wifi-password"
   music_assistant_token: "your-music-assistant-long-lived-token"
   ```

2. Adjust the substitutions in `esp32c6_touch_lcd.yaml` for your Music Assistant player and server:

   ```yaml
   substitutions:
     music_player: media_player.home_sendspins
     music_assistant_url: "http://192.168.1.234:8095/api"
   ```

3. Validate, compile, and upload with ESPHome:

   ```bash
   esphome config esp32c6_touch_lcd.yaml
   esphome compile esp32c6_touch_lcd.yaml
   esphome upload --device <device-ip> esp32c6_touch_lcd.yaml
   ```

For initial serial flashing, write `firmware.factory.bin` at address `0x0` (not the OTA binary).

## Repository layout

| File | Purpose |
| --- | --- |
| `esp32c6_touch_lcd.yaml` | ESPHome configuration, LVGL UI, touch handling, backlight/idle logic |
| `music_picks.h` | Music Assistant recommendation fetch, streaming JSON reader, section data |
| `art_cache.h` | Shared JPEGDEC/HTTP artwork loader and 12-slot LVGL image cache |
| `secrets.yaml.example` | Credential template |
| `assets/banner.jpg` | README banner composed from photos of the running device |
