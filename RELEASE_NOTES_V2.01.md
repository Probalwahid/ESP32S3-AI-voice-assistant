# Release Notes — V2.01

**Release Tag:** `V2.01`  
**Target Hardware:** MINI ESP32-S3-N16R8 (`OPI PSRAM` enabled)  
**Arduino-ESP32 Core:** `v3.0.7+`

## Highlights

- **Dual-Core FreeRTOS Audio Architecture:**
  - **Core 0 `MicI2S` (Priority 3):** Dedicated `I2S_NUM_0` RX capture for INMP441 (32-bit left channel), DC blocker, adaptive noise floor, and 300 ms VAD pre-roll ring buffer.
  - **Core 0 `SpkI2S` (Priority 4):** Dedicated `I2S_NUM_1` TX playback for MAX98357A backed by a 2 MB PSRAM FreeRTOS stream buffer (`32 KB` SRAM fallback).
  - **Core 1 `loopTask`:** Non-blocking Wi-Fi/mDNS (`kumir.local`), WebSocket client (`ws://<BACKEND_HOST>:8000/ws`), on-device MCP command handler, VAD/button state machine, battery monitor, status LED PWM, and 20 FPS OLED UI.
- **Improved Voice & Conversation Handling:**
  - 300 ms VAD pre-roll, adaptive noise floor, onset filter, no-speech timeout, and barge-in/cancel support without stale reply overrides.
  - Idle NTP clock display (POSIX timezone configurable) and scrolling OLED transcript with Bengali UTF-8 to Banglish transliteration.
  - NVS persistence (`Preferences`) for relay states, speaker volume, and Auto-VAD preference.
- **Hardware & Safety Fixes:**
  - Preloads relay output latches via `gpio_set_level()` before `pinMode()` to prevent boot glitches on active-low relays.
  - Rejects relay MCP commands that omit an explicit valid channel (`1`/`2`) or state.
  - Separates LED and servo onto independent LEDC channels/timers (Channel `0` at 5 kHz 8-bit, Channel `2` at 50 Hz 14-bit).
  - Prevents TTS audio drops on fast backend bursts, handles fragmented binary WebSocket PCM frames with odd-byte carry alignment, and fixes premature IDLE transitions during TTS stream gaps.
  - Refreshes `loop()` timestamps after blocking network calls to prevent stale `THINKING`/`LISTENING` timeouts.
- **Clean Secret Separation:**
  - Credentials (`WIFI_SSID`, `WIFI_PASSWORD`, `BACKEND_HOST`, `BACKEND_AUTH_TOKEN`) are isolated in `firmware/config/secrets.h` (git-ignored) with a safe placeholder template at `firmware/config/secrets.h.example`.

## Hardware Pin Map (`firmware/config/pins.h` — V2.01)

| Peripheral | Signal | ESP32-S3 GPIO |
| --- | --- | --- |
| INMP441 Microphone (I2S0 RX) | SCK (`I2S_MIC_BCK`) | GPIO 15 |
| INMP441 Microphone (I2S0 RX) | WS (`I2S_MIC_WS`) | GPIO 16 |
| INMP441 Microphone (I2S0 RX) | SD (`I2S_MIC_DATA`) | GPIO 17 |
| MAX98357A Amplifier (I2S1 TX) | BCLK (`I2S_SPK_BCK`) | GPIO 4 |
| MAX98357A Amplifier (I2S1 TX) | LRC (`I2S_SPK_WS`) | GPIO 5 |
| MAX98357A Amplifier (I2S1 TX) | DIN (`I2S_SPK_DATA`) | GPIO 6 |
| OLED Display (I2C, SH1106/SSD1306) | SDA (`I2C_SDA`) | GPIO 8 |
| OLED Display (I2C, SH1106/SSD1306) | SCL (`I2C_SCL`) | GPIO 9 |
| Push-to-Talk Button | `BUTTON_PIN` | GPIO 21 |
| Status LED (PWM) | `LED_PIN` | GPIO 2 |
| Servo (50 Hz PWM) | `SERVO_PIN` | GPIO 14 |
| Relay 1 | `GPIO_RELAY1` | GPIO 11 |
| Relay 2 | `GPIO_RELAY2` | GPIO 12 |
| Power Enable | `POWER_ENABLE_PIN` | GPIO 13 |
| Battery ADC (optional divider) | `BATTERY_ADC_PIN` | GPIO 1 |

## Quick Setup

1. Copy `firmware/config/secrets.h.example` to `firmware/config/secrets.h` and set your Wi-Fi and backend values.
2. In Arduino IDE 2.x, select **ESP32S3 Dev Module** (Arduino-ESP32 Core `v3.0.7+`) with **PSRAM: OPI PSRAM** enabled.
3. Open `firmware/ESP32_S3_Voice_Assistant.ino`, verify `firmware/config/pins.h` and `firmware/config/config.h`, and upload.
