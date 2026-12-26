// KUMIR firmware V2.01 - general settings
// Wi-Fi and backend credentials live in secrets.h (keep it out of Git).
#pragma once
#include <Arduino.h>
#include "secrets.h"

// ---------------- Device identity ----------------
#define DEVICE_ID          "kumir-s3-01"
#define DEVICE_NAME        "KUMIR"
#define FIRMWARE_VERSION   "V2.01"
#define MDNS_HOSTNAME      "kumir"            // http://kumir.local

// ---------------- Serial logging ----------------
#define DEBUG_SERIAL_BAUD  115200
#define LOGF(fmt, ...)     Serial.printf(fmt "\n", ##__VA_ARGS__)

// ---------------- Backend ----------------
#define BACKEND_PORT       8000
#define BACKEND_WS_PATH    "/ws"
#define WS_MAX_JSON_BYTES  4096

// ---------------- Audio ----------------
#define SAMPLE_RATE          16000   // mic and speaker; backend must send 16 kHz
#define AUDIO_FRAME_SAMPLES  320     // 20 ms per frame
#define MIC_QUEUE_DEPTH      16      // ~320 ms of network jitter
#define MIC_DIGITAL_GAIN     4.0f    // raise if quiet, lower if clipping
#define DEFAULT_SPEAKER_VOL  60      // 0..100

// ---------------- Voice activity detection ----------------
#define ENABLE_AUTO_VAD_DEFAULT  0         // 0 = push-to-talk (long press toggles)
#define VAD_START_RMS_THRESHOLD  900       // tune on the bench
#define VAD_STOP_RMS_THRESHOLD   500       // keep below the start threshold
#define VAD_SILENCE_TIMEOUT_MS   1200UL    // end of speech
#define MAX_LISTEN_DURATION_MS   10000UL
#define THINKING_TIMEOUT_MS      30000UL

// ---------------- System ----------------
#define WDT_TIMEOUT_MS     10000
#define WIFI_RETRY_MS      10000UL
#define TIMEZONE_POSIX     "<+06>-6"       // Asia/Dhaka

// ---------------- OLED ----------------
#define DISPLAY_DRIVER_SH1106  1           // 1 = SH1106, 0 = SSD1306
#define I2C_FREQ               400000
#define OLED_REFRESH_MS        50UL        // 20 FPS

// ---------------- Power ----------------
#define ENABLE_BATTERY_MONITOR  0          // set 1 only with a voltage divider fitted
#define BATTERY_DIVIDER_RATIO   2.0f       // e.g. 100k + 100k

// ---------------- Relays ----------------
#define RELAY_ACTIVE_LOW   1               // most relay modules; verify yours
