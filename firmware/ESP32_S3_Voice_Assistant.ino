/*
 * ============================================================================
 * KUMIR — ESP32-S3 AI Voice Assistant (Firmware V2.01)
 * Architecture: Dual-Core FreeRTOS
 *   - Core 0 MicI2S (Prio 3): INMP441 I2S0 RX, DC blocker, noise floor, pre-roll
 *   - Core 0 SpkI2S (Prio 4): MAX98357A I2S1 TX, fed from a PSRAM stream buffer
 *   - Core 1 loopTask:        Wi-Fi/mDNS, WebSocket, MCP, VAD, OLED
 * Target: ESP32-S3 (N16R8), Arduino-ESP32 Core 3.0.7+. Enable "OPI PSRAM".
 *
 * V2.01 changes
 *   FIX  Relays: output latch is now really set before pinMode()
 *   FIX  LED and servo no longer share one LEDC timer
 *   FIX  TTS audio no longer dropped when backend streams faster than real time
 *   FIX  Instant THINKING/LISTENING timeout caused by a stale loop() timestamp
 *   FIX  Barge-in / cancel no longer overridden by the old reply
 *   FIX  Premature IDLE during TTS stream gaps (self-triggering VAD)
 *   FIX  Fragmented binary WS frames, battery sampling rate, OLED footer width
 *   FIX  Relay command without explicit channel/state is rejected
 *   NEW  300 ms VAD pre-roll, adaptive noise floor, onset filter,
 *        no-speech timeout, idle clock, longer scrolling transcript
 * ============================================================================
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <freertos/stream_buffer.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <atomic>
#include <math.h>
#include <string.h>
#include <time.h>
#include "config/config.h"
#include "config/pins.h"

// ================= TUNABLES (override in config.h if needed) =================
#ifndef SPK_BUFFER_PSRAM_BYTES
#define SPK_BUFFER_PSRAM_BYTES  (2UL * 1024UL * 1024UL)  // ~65 s @ 16 kHz mono
#endif
#ifndef SPK_BUFFER_SRAM_BYTES
#define SPK_BUFFER_SRAM_BYTES   (32UL * 1024UL)          // fallback, ~1 s
#endif
#ifndef PREROLL_FRAMES
#define PREROLL_FRAMES          ((SAMPLE_RATE * 3 / 10) / AUDIO_FRAME_SAMPLES)
#endif
#ifndef VAD_ONSET_FRAMES
#define VAD_ONSET_FRAMES        3
#endif
#ifndef VAD_COOLDOWN_MS
#define VAD_COOLDOWN_MS         800UL
#endif
#ifndef NO_SPEECH_TIMEOUT_MS
#define NO_SPEECH_TIMEOUT_MS    5000UL
#endif
#ifndef SPK_IDLE_FALLBACK_MS
#define SPK_IDLE_FALLBACK_MS    2500UL   // used only if backend sends no tts_end
#endif
#ifndef DROP_REPLY_MAX_MS
#define DROP_REPLY_MAX_MS       15000UL
#endif

#define STATUS_CAP 193

// Plain C++98 enum (avoids Arduino IDE 2.x ctags auto-prototype bug)
enum AssistantState {
  STATE_BOOT = 0,
  STATE_OFFLINE,
  STATE_IDLE,
  STATE_LISTENING,
  STATE_THINKING,
  STATE_SPEAKING
};

// Fixed-size mic packet (zero heap allocation in audio hot paths)
struct AudioChunk {
  uint16_t sampleCount;
  int16_t  samples[AUDIO_FRAME_SAMPLES];
};

// ================= HARDWARE OBJECTS =================
#if DISPLAY_DRIVER_SH1106
  U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
#else
  U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
#endif

WebSocketsClient webSocket;
Preferences      prefs;

static i2s_chan_handle_t rxHandle = nullptr;
static i2s_chan_handle_t txHandle = nullptr;

// ================= RTOS SYNCHRONIZATION =================
static QueueHandle_t        micToNetQueue = nullptr;
static StreamBufferHandle_t spkStream     = nullptr;
static StaticStreamBuffer_t spkStreamCtrl;
static TaskHandle_t         micTaskHandle = nullptr;
static TaskHandle_t         spkTaskHandle = nullptr;
static portMUX_TYPE         stateMux      = portMUX_INITIALIZER_UNLOCKED;

// Speaker byte counters: flushing without resetting a buffer that is in use
static std::atomic<uint32_t> gSpkIn{0};       // written by loopTask only
static std::atomic<uint32_t> gSpkOut{0};      // written by SpkI2S only
static std::atomic<uint32_t> gSpkFlushTo{0};  // written by loopTask only

// ================= SHARED RUNTIME STATE =================
static volatile uint8_t  gState        = STATE_BOOT;
static volatile uint16_t gMicRms       = 0;
static volatile uint16_t gOnsetRun     = 0;   // frames above start threshold
static volatile uint16_t gVoiceRun     = 0;   // frames above stop threshold
static volatile uint16_t gStopThr      = VAD_STOP_RMS_THRESHOLD;
static volatile uint8_t  gSpeakerVol   = DEFAULT_SPEAKER_VOL;
static volatile bool     gSpeakerMuted = false;
static volatile bool     gAutoVad      = (ENABLE_AUTO_VAD_DEFAULT != 0);
static volatile bool     gAudioReady   = false;
static volatile bool     gWsConnected  = false;
static volatile bool     gSpkPlaying   = false;
static volatile bool     gUsePreroll   = false;

static bool     gRelay1State  = false;
static bool     gRelay2State  = false;
static uint8_t  gServoAngle   = 90;
static int8_t   gBatteryPct   = -1;
static float    gBatteryVolts = 0.0f;

static uint32_t gListenStartMs   = 0;
static uint32_t gThinkingStartMs = 0;
static uint32_t gLastVoiceMs     = 0;
static uint32_t gLastSpkRxMs     = 0;
static uint32_t gIdleSinceMs     = 0;
static uint32_t gLastWifiTryMs   = 0;
static uint32_t gLastOledMs      = 0;
static uint32_t gDropSinceMs     = 0;
static bool     gHeardSpeech     = false;
static bool     gDropReply       = false;
static bool     gTtsEnded        = false;
static bool     gMdnsStarted     = false;
static bool     gWsStarted       = false;

// Odd-byte carry state for incoming WS binary PCM alignment
static bool     gPcmCarryValid = false;
static uint8_t  gPcmCarryByte  = 0;
static bool     gFragIsBinary  = false;

// MCP LED override state (supports PWM brightness from docs/MCP.md)
static bool     gLedOverride      = false;
static bool     gLedOverrideBlink = false;
static bool     gLedOverrideOn    = false;
static uint8_t  gLedOverrideBri   = 255;
static uint32_t gLedOverrideUntil = 0;

// Thread-safe status banner for OLED
static char     gStatusLine[STATUS_CAP] = "Booting KUMIR...";
static uint32_t gStatusSinceMs          = 0;

// ================= BENGALI UTF-8 -> BANGLISH (PROGMEM) =================
static const char BN_TABLE[53][4] PROGMEM = {
  "o","a","i","i","u","u","ri","","","","e","oi","","","o","ou",
  "k","kh","g","gh","ng","ch","chh","j","jh","n","t","th","d","dh","n",
  "t","th","d","dh","n","","p","ph","b","bh","m","j","r","","l","","","",
  "sh","sh","s","h"
};

static void bnMapChar(uint16_t c, char* out, size_t cap) {
  if (c >= 0x0985 && c <= 0x09B9) {
    strncpy_P(out, BN_TABLE[c - 0x0985], cap - 1);
    out[cap - 1] = '\0';
    return;
  }
  const char* s = "";
  switch (c) {
    case 0x0982: s = "ng"; break; case 0x0983: s = "h";  break;
    case 0x09BE: s = "a";  break; case 0x09BF: case 0x09C0: s = "i"; break;
    case 0x09C1: case 0x09C2: s = "u"; break;
    case 0x09C3: s = "ri"; break; case 0x09C7: s = "e";  break;
    case 0x09C8: s = "oi"; break; case 0x09CB: s = "o";  break;
    case 0x09CC: s = "ou"; break; case 0x09CE: s = "t";  break;
    case 0x09DC: s = "r";  break; case 0x09DD: s = "rh"; break;
    case 0x09DF: s = "y";  break; case 0x0964: s = ".";  break;
    default:     s = "";   break;
  }
  strlcpy(out, s, cap);
}

static void sanitizeToAscii(const char* in, char* out, size_t cap) {
  if (!cap) return;
  size_t n = 0;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(in ? in : "");
  char mapped[4];
  while (*p && n + 1 < cap) {
    if (*p < 0x80) {
      out[n++] = (*p < 0x20) ? ' ' : (char)*p;
      p++;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
      uint16_t c = ((uint16_t)(p[0] & 0x0F) << 12) |
                   ((uint16_t)(p[1] & 0x3F) << 6)  |
                   ((uint16_t)(p[2] & 0x3F));
      p += 3;
      // Handle Nukta combinations
      if (p[0] == 0xE0 && p[1] == 0xA6 && p[2] == 0xBC) {
        if      (c == 0x09A1) c = 0x09DC;
        else if (c == 0x09A2) c = 0x09DD;
        else if (c == 0x09AF) c = 0x09DF;
        p += 3;
      }
      // Handle decomposed O-kar / OU-kar
      if (c == 0x09C7 && p[0] == 0xE0 && p[1] == 0xA6 && p[2] == 0xBE) {
        c = 0x09CB; p += 3;
      } else if (c == 0x09C7 && p[0] == 0xE0 && p[1] == 0xA7 && p[2] == 0x97) {
        c = 0x09CC; p += 3;
      }
      if (c >= 0x09E6 && c <= 0x09EF) {
        out[n++] = (char)('0' + (c - 0x09E6));
      } else {
        bnMapChar(c, mapped, sizeof(mapped));
        for (const char* s = mapped; *s && n + 1 < cap; s++) out[n++] = *s;
      }
    } else {
      p++;
    }
  }
  out[n] = '\0';
}

// ================= WATCHDOG & THREAD-SAFE STATE HELPERS =================
static void subscribeCurrentTaskToWdt() {
  if (esp_task_wdt_status(nullptr) != ESP_OK) {
    esp_task_wdt_add(nullptr);
  }
}

static void setStatusLine(const char* text) {
  char clean[STATUS_CAP];
  sanitizeToAscii(text, clean, sizeof(clean));
  portENTER_CRITICAL(&stateMux);
  strlcpy(gStatusLine, clean, sizeof(gStatusLine));
  portEXIT_CRITICAL(&stateMux);
  gStatusSinceMs = millis();
}

static void getStatusLine(char* dst, size_t cap) {
  portENTER_CRITICAL(&stateMux);
  strlcpy(dst, gStatusLine, cap);
  portEXIT_CRITICAL(&stateMux);
}

static void setAssistantState(uint8_t nextState, const char* msg) {
  if (nextState == STATE_SPEAKING) {
    gLastSpkRxMs = millis(); // Prevents premature idle before first binary packet
    gTtsEnded    = false;
  } else if (nextState == STATE_THINKING) {
    gThinkingStartMs = millis();
    gTtsEnded        = false;
  } else if (nextState == STATE_IDLE) {
    gIdleSinceMs = millis(); // Starts VAD cooldown
  }
  gState = nextState;
  if (msg) setStatusLine(msg);
}

static void resetPcmCarry() {
  gPcmCarryValid = false;
  gPcmCarryByte  = 0;
}

// Producer side (loopTask): everything queued so far will be discarded
static void flushSpeaker() {
  gSpkFlushTo.store(gSpkIn.load());
  resetPcmCarry();
}

static bool speakerHasPending() {
  return (int32_t)(gSpkIn.load() - gSpkOut.load()) > 0;
}

static bool isDroppingReply() {
  if (gDropReply && (uint32_t)(millis() - gDropSinceMs) >= DROP_REPLY_MAX_MS) {
    gDropReply = false;
  }
  return gDropReply;
}

// ================= HARDWARE ACTUATORS & NVS PERSISTENCE =================
static uint8_t relayLevel(bool on) {
#if RELAY_ACTIVE_LOW
  return on ? LOW : HIGH;
#else
  return on ? HIGH : LOW;
#endif
}

static void initRelayPin(uint8_t pin, bool on) {
  // digitalWrite() is ignored by Core 3.x before pinMode(), so preload the
  // output latch through the IDF driver first.
  gpio_set_level((gpio_num_t)pin, relayLevel(on));
  pinMode(pin, OUTPUT);
  digitalWrite(pin, relayLevel(on));
}

static void setRelayState(uint8_t idx, bool on, bool persist) {
  if (idx == 1) {
    bool changed = (gRelay1State != on);
    gRelay1State = on;
    digitalWrite(GPIO_RELAY1, relayLevel(on));
    if (persist && changed) prefs.putBool("r1", on);
  } else if (idx == 2) {
    bool changed = (gRelay2State != on);
    gRelay2State = on;
    digitalWrite(GPIO_RELAY2, relayLevel(on));
    if (persist && changed) prefs.putBool("r2", on);
  }
}

static void setServoAngle(uint8_t angle) {
  if (angle > 180) angle = 180;
  gServoAngle = angle;
  // 50Hz period = 20,000 us; 14-bit resolution = 16383 max duty
  uint32_t pulseUs = 500UL + ((uint32_t)angle * 2000UL) / 180UL;
  uint32_t duty    = (pulseUs * 16383UL) / 20000UL;
  ledcWrite(SERVO_PIN, duty);
}

static void loadPersistedStateAndInitRelays() {
  prefs.begin("kumir_cfg", false);
  gRelay1State = prefs.getBool("r1", false);
  gRelay2State = prefs.getBool("r2", false);
  gSpeakerVol  = prefs.getUChar("vol", DEFAULT_SPEAKER_VOL);
  if (gSpeakerVol > 100) gSpeakerVol = DEFAULT_SPEAKER_VOL;
  gAutoVad     = prefs.getBool("vad", ENABLE_AUTO_VAD_DEFAULT != 0);

  initRelayPin(GPIO_RELAY1, gRelay1State);
  initRelayPin(GPIO_RELAY2, gRelay2State);

  LOGF("[NVS] Restored R1=%d R2=%d Vol=%u%% VAD=%d",
       (int)gRelay1State, (int)gRelay2State, (unsigned)gSpeakerVol, (int)gAutoVad);
}

// ================= I2S DUAL-PORT INITIALIZATION =================
static bool initializeAudioI2S() {
  // 1. I2S_NUM_0 RX: INMP441 MEMS Microphone (32-bit Left Channel)
  i2s_chan_config_t rxChanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  rxChanCfg.dma_desc_num  = 6;
  rxChanCfg.dma_frame_num = AUDIO_FRAME_SAMPLES;

  if (i2s_new_channel(&rxChanCfg, nullptr, &rxHandle) != ESP_OK) {
    LOGF("[Audio] Failed to allocate I2S0 RX channel");
    return false;
  }

  i2s_std_clk_config_t  rxClkCfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
  i2s_std_slot_config_t rxSlotCfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                                      I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
  rxSlotCfg.slot_mask = I2S_STD_SLOT_LEFT;

  i2s_std_config_t rxStdCfg;
  memset(&rxStdCfg, 0, sizeof(rxStdCfg));
  rxStdCfg.clk_cfg  = rxClkCfg;
  rxStdCfg.slot_cfg = rxSlotCfg;
  rxStdCfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  rxStdCfg.gpio_cfg.bclk = (gpio_num_t)I2S_MIC_BCK;
  rxStdCfg.gpio_cfg.ws   = (gpio_num_t)I2S_MIC_WS;
  rxStdCfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
  rxStdCfg.gpio_cfg.din  = (gpio_num_t)I2S_MIC_DATA;

  if (i2s_channel_init_std_mode(rxHandle, &rxStdCfg) != ESP_OK ||
      i2s_channel_enable(rxHandle) != ESP_OK) {
    LOGF("[Audio] Failed to start I2S0 RX");
    return false;
  }

  // 2. I2S_NUM_1 TX: MAX98357A (16-bit Mono duplicated to L+R slots)
  i2s_chan_config_t txChanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  txChanCfg.dma_desc_num  = 6;
  txChanCfg.dma_frame_num = AUDIO_FRAME_SAMPLES;
  txChanCfg.auto_clear    = true; // Zero-fills DMA on underrun

  if (i2s_new_channel(&txChanCfg, &txHandle, nullptr) != ESP_OK) {
    LOGF("[Audio] Failed to allocate I2S1 TX channel");
    return false;
  }

  i2s_std_clk_config_t  txClkCfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
  i2s_std_slot_config_t txSlotCfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                                      I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  txSlotCfg.slot_mask = I2S_STD_SLOT_BOTH;

  i2s_std_config_t txStdCfg;
  memset(&txStdCfg, 0, sizeof(txStdCfg));
  txStdCfg.clk_cfg  = txClkCfg;
  txStdCfg.slot_cfg = txSlotCfg;
  txStdCfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  txStdCfg.gpio_cfg.bclk = (gpio_num_t)I2S_SPK_BCK;
  txStdCfg.gpio_cfg.ws   = (gpio_num_t)I2S_SPK_WS;
  txStdCfg.gpio_cfg.dout = (gpio_num_t)I2S_SPK_DATA;
  txStdCfg.gpio_cfg.din  = I2S_GPIO_UNUSED;

  if (i2s_channel_init_std_mode(txHandle, &txStdCfg) != ESP_OK ||
      i2s_channel_enable(txHandle) != ESP_OK) {
    LOGF("[Audio] Failed to start I2S1 TX");
    return false;
  }

  LOGF("[Audio] Dual I2S ready @ %dHz", SAMPLE_RATE);
  return true;
}

static bool initializeSpeakerBuffer() {
  size_t bytes = SPK_BUFFER_PSRAM_BYTES;
  uint8_t* mem = (uint8_t*)heap_caps_malloc(bytes + 1, MALLOC_CAP_SPIRAM);
  if (!mem) {
    bytes = SPK_BUFFER_SRAM_BYTES;
    mem = (uint8_t*)heap_caps_malloc(bytes + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    LOGF("[Audio] No PSRAM! Long replies will be cut. Enable OPI PSRAM.");
  }
  if (!mem) return false;
  spkStream = xStreamBufferCreateStatic(bytes + 1, 1, mem, &spkStreamCtrl);
  return spkStream != nullptr;
}

// ================= CORE 0 REAL-TIME AUDIO TASKS =================
static void micCaptureTask(void* pvParameters) {
  (void)pvParameters;
  subscribeCurrentTaskToWdt();

  static int32_t    rawMic32[AUDIO_FRAME_SAMPLES];
  static AudioChunk rxChunk;
  static AudioChunk preRoll[PREROLL_FRAMES];
  uint16_t preHead = 0, preCount = 0;
  bool  wasListening = false;
  float dcEstimate   = 0.0f;
  float noiseFloor   = 0.0f;

  for (;;) {
    esp_task_wdt_reset();

    size_t bytesRead = 0;
    esp_err_t err = i2s_channel_read(rxHandle, rawMic32, sizeof(rawMic32),
                                     &bytesRead, pdMS_TO_TICKS(100));
    if (err != ESP_OK || bytesRead < sizeof(int32_t)) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    uint16_t count = (uint16_t)(bytesRead / sizeof(int32_t));
    if (count > AUDIO_FRAME_SAMPLES) count = AUDIO_FRAME_SAMPLES;

    float sumSq = 0.0f;
    for (uint16_t i = 0; i < count; ++i) {
      float s = (float)rawMic32[i] / 65536.0f;  // keep low bits before gain
      dcEstimate += 0.005f * (s - dcEstimate);  // DC blocker
      float ac = (s - dcEstimate) * MIC_DIGITAL_GAIN;

      if (ac > 32767.0f)       ac = 32767.0f;
      else if (ac < -32768.0f) ac = -32768.0f;

      rxChunk.samples[i] = (int16_t)ac;
      sumSq += ac * ac;
    }
    rxChunk.sampleCount = count;

    float rms = sqrtf(sumSq / (float)count);
    gMicRms = (uint16_t)rms;

    // Adaptive thresholds: config values are the minimum, capped above
    if (gState == STATE_IDLE) {
      noiseFloor += ((rms > noiseFloor) ? 0.005f : 0.05f) * (rms - noiseFloor);
    }
    float startThr = fmaxf((float)VAD_START_RMS_THRESHOLD,
                           fminf(noiseFloor * 2.5f, 3.0f * VAD_START_RMS_THRESHOLD));
    float stopThr  = fmaxf((float)VAD_STOP_RMS_THRESHOLD,
                           fminf(noiseFloor * 1.6f, 2.0f * VAD_START_RMS_THRESHOLD));
    gStopThr  = (uint16_t)stopThr;
    gOnsetRun = (rms >= startThr) ? (uint16_t)min(gOnsetRun + 1, 1000) : 0;
    gVoiceRun = (rms >= stopThr)  ? (uint16_t)min(gVoiceRun + 1, 1000) : 0;

    bool listening = (gState == STATE_LISTENING && gWsConnected);
    if (listening) {
      if (!wasListening && gUsePreroll) {
        for (uint16_t k = 0; k < preCount; ++k) {
          uint16_t idx = (preHead + PREROLL_FRAMES - preCount + k) % PREROLL_FRAMES;
          xQueueSend(micToNetQueue, &preRoll[idx], 0);
        }
      }
      preCount = 0;
      xQueueSend(micToNetQueue, &rxChunk, 0); // Non-blocking drop on network stall
    } else {
      preRoll[preHead] = rxChunk;
      preHead = (preHead + 1) % PREROLL_FRAMES;
      if (preCount < PREROLL_FRAMES) preCount++;
    }
    wasListening = listening;
  }
}

static void spkPlaybackTask(void* pvParameters) {
  (void)pvParameters;
  subscribeCurrentTaskToWdt();

  static int16_t pcm[AUDIO_FRAME_SAMPLES];

  for (;;) {
    esp_task_wdt_reset();

    size_t got = xStreamBufferReceive(spkStream, pcm, sizeof(pcm), pdMS_TO_TICKS(100));
    if (got == 0) {
      gSpkPlaying = false;
      continue;
    }

    gSpkPlaying = true;
    uint32_t outAfter = gSpkOut.load() + (uint32_t)got;
    bool discard = (int32_t)(gSpkFlushTo.load() - outAfter) >= 0;
    gSpkOut.store(outAfter);
    if (discard) continue;

    uint8_t vol = gSpeakerMuted ? 0 : gSpeakerVol;
    if (vol < 100) {
      for (size_t i = 0; i < got / sizeof(int16_t); ++i) {
        pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
      }
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(pcm);
    size_t left = got;
    while (left > 0) {
      size_t written = 0;
      esp_err_t e = i2s_channel_write(txHandle, p, left, &written, pdMS_TO_TICKS(200));
      p    += written;
      left -= written;
      if (e != ESP_OK && written == 0) break;
    }
  }
}

// ================= WEBSOCKET & JSON MCP PROTOCOL =================
static void flushMicQueueToWs(uint16_t maxFrames) {
  static AudioChunk txMicChunk; // Core 1 loopTask only
  uint16_t sent = 0;
  while (gWsConnected && sent < maxFrames &&
         xQueueReceive(micToNetQueue, &txMicChunk, 0) == pdTRUE) {
    webSocket.sendBIN(reinterpret_cast<uint8_t*>(txMicChunk.samples),
                      txMicChunk.sampleCount * sizeof(int16_t));
    sent++;
  }
}

static void sendWsJsonEvent(const char* eventName, const char* detail) {
  if (!gWsConnected) return;
  JsonDocument doc;
  doc["type"]      = "device_event";
  doc["device_id"] = DEVICE_ID;
  doc["event"]     = eventName;
  if (detail && detail[0]) doc["detail"] = detail;

  static char outBuf[256];
  size_t n = serializeJson(doc, outBuf, sizeof(outBuf));
  if (n > 0 && n < sizeof(outBuf)) {
    webSocket.sendTXT(outBuf, n);
  }
}

static void sendMcpAck(const char* cmd, bool ok, const char* info) {
  if (!gWsConnected) return;
  JsonDocument doc;
  doc["type"]      = "mcp_ack";
  doc["device_id"] = DEVICE_ID;
  doc["command"]   = cmd ? cmd : "unknown";
  doc["ok"]        = ok;
  if (info && info[0]) doc["info"] = info;

  static char ackBuf[256];
  size_t n = serializeJson(doc, ackBuf, sizeof(ackBuf));
  if (n > 0 && n < sizeof(ackBuf)) {
    webSocket.sendTXT(ackBuf, n);
  }
}

// Stop the current reply locally and tell the backend to stop generating it
static void cancelReply(const char* why) {
  flushSpeaker();
  gDropReply   = true;
  gDropSinceMs = millis();
  sendWsJsonEvent("cancel", why);
}

static void startListening(const char* reason, bool usePreroll) {
  if (!gWsConnected || !gAudioReady) {
    setStatusLine(gWsConnected ? "Audio not ready!" : "Backend offline!");
    return;
  }
  gUsePreroll = usePreroll;
  xQueueReset(micToNetQueue);
  gListenStartMs = millis();
  gLastVoiceMs   = gListenStartMs;
  gHeardSpeech   = usePreroll; // VAD trigger means speech was already heard
  setAssistantState(STATE_LISTENING, reason ? reason : "Listening...");
  sendWsJsonEvent("listen_start", reason);
  LOGF("[State] LISTENING (%s)", reason ? reason : "manual");
}

static void stopListeningAndCommit() {
  if (gState != STATE_LISTENING) return;
  flushMicQueueToWs(MIC_QUEUE_DEPTH + PREROLL_FRAMES);
  if (!gWsConnected || gState != STATE_LISTENING) return; // dropped mid-flush
  gDropReply = false;
  setAssistantState(STATE_THINKING, "Thinking...");
  sendWsJsonEvent("listen_stop", "end_of_speech");
  LOGF("[State] THINKING");
}

static void handleIncomingJson(const uint8_t* payload, size_t length) {
  if (!payload || length == 0 || length > WS_MAX_JSON_BYTES) {
    LOGF("[WS] Rejected JSON frame (size=%u)", (unsigned)length);
    return;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    LOGF("[WS] JSON parse error: %s", err.c_str());
    return;
  }

  const char* msgType = doc["type"] | "";

  // 1. Device MCP Commands (aligned with docs/MCP.md)
  if (strcmp(msgType, "device_mcp") == 0) {
    const char* cmd = doc["command"] | "";
    JsonObject params = doc["params"].as<JsonObject>();

    if (strcmp(cmd, "led_control") == 0) {
      const char* action = params["action"] | "off";
      uint32_t durMs     = params["duration"] | 3000UL;
      int bri            = constrain((int)(params["brightness"] | 255), 0, 255);
      gLedOverride       = true;
      gLedOverrideBlink  = (strcmp(action, "blink") == 0);
      gLedOverrideOn     = (strcmp(action, "on") == 0);
      gLedOverrideBri    = (uint8_t)bri;
      gLedOverrideUntil  = (durMs > 0) ? (millis() + durMs) : 0;
      sendMcpAck(cmd, true, action);
      return;
    }

    if (strcmp(cmd, "relay_control") == 0 || strcmp(cmd, "gpio_control") == 0) {
      // Mains loads: never guess a missing channel or state
      JsonVariant st = params["state"];
      bool stateOk = st.is<bool>() ||
                     (st.is<int>() && (st.as<int>() == 0 || st.as<int>() == 1));
      int ch = params["channel"] | 0;
      if ((ch == 1 || ch == 2) && stateOk) {
        bool on = st.is<bool>() ? st.as<bool>() : (st.as<int>() == 1);
        setRelayState((uint8_t)ch, on, true);
        char info[32];
        snprintf(info, sizeof(info), "R%d=%s", ch, on ? "ON" : "OFF");
        setStatusLine(info);
        sendMcpAck(cmd, true, info);
      } else {
        sendMcpAck(cmd, false, "invalid_channel_or_state");
      }
      return;
    }

    if (strcmp(cmd, "servo_control") == 0) {
      int angle = constrain((int)(params["angle"] | 90), 0, 180);
      setServoAngle((uint8_t)angle);
      char info[24];
      snprintf(info, sizeof(info), "Servo %d deg", angle);
      setStatusLine(info);
      sendMcpAck(cmd, true, info);
      return;
    }

    if (strcmp(cmd, "speaker_control") == 0) {
      if (!params["volume"].isNull()) {
        uint8_t vol = (uint8_t)constrain(params["volume"].as<int>(), 0, 100);
        if (vol != gSpeakerVol) {
          gSpeakerVol = vol;
          prefs.putUChar("vol", gSpeakerVol);
        }
      }
      if (!params["mute"].isNull()) {
        gSpeakerMuted = params["mute"].as<bool>();
      }
      sendMcpAck(cmd, true, gSpeakerMuted ? "muted" : "updated");
      return;
    }

    if (strcmp(cmd, "display_text") == 0) {
      const char* text = params["text"] | "";
      setStatusLine(text);
      sendMcpAck(cmd, true, "shown");
      return;
    }

    sendMcpAck(cmd, false, "unknown_command");
    return;
  }

  // 2. Assistant Transcript / Status Updates from Backend
  if (strcmp(msgType, "assistant_text") == 0 || strcmp(msgType, "status") == 0) {
    // Late messages of an old reply must not override listening / cancel
    if (gState == STATE_LISTENING || isDroppingReply()) return;
    const char* text  = doc["text"] | "";
    const char* state = doc["state"] | "";
    if (strcmp(state, "idle") == 0) {
      if (gState == STATE_SPEAKING) {      // let buffered audio finish first
        gTtsEnded = true;
        if (text[0]) setStatusLine(text);
      } else {
        setAssistantState(STATE_IDLE, text[0] ? text : "Ready");
      }
    }
    else if (strcmp(state, "speaking") == 0) setAssistantState(STATE_SPEAKING, text[0] ? text : "Speaking...");
    else if (strcmp(state, "thinking") == 0) setAssistantState(STATE_THINKING, text[0] ? text : "Thinking...");
    else if (text[0])                        setStatusLine(text);
    return;
  }

  // 3. Backend explicit end-of-TTS signal
  if (strcmp(msgType, "tts_end") == 0) {
    resetPcmCarry();
    if (gDropReply) gDropReply = false;   // old reply is over
    else            gTtsEnded  = true;    // updateVoiceLogic() waits for playback
  }
}

static void pushSpeakerBytes(const uint8_t* data, size_t len) {
  if (len == 0) return;
  if (xStreamBufferSpacesAvailable(spkStream) < len) {
    LOGF("[Audio] Speaker buffer full, dropped %u bytes", (unsigned)len);
    return;
  }
  size_t sent = xStreamBufferSend(spkStream, data, len, 0);
  gSpkIn.fetch_add((uint32_t)sent);
}

static void enqueueIncomingPcm(const uint8_t* data, size_t len) {
  if (!gAudioReady || !data || len == 0) return;
  if (gState == STATE_LISTENING || isDroppingReply()) {
    resetPcmCarry();
    return;
  }
  gLastSpkRxMs = millis();
  gTtsEnded    = false;
  if (gState != STATE_SPEAKING) {
    setAssistantState(STATE_SPEAKING, "Speaking...");
  }

  // Always push an even number of bytes (little-endian s16)
  if (gPcmCarryValid) {
    uint8_t pair[2] = { gPcmCarryByte, data[0] };
    pushSpeakerBytes(pair, 2);
    gPcmCarryValid = false;
    data++;
    len--;
  }
  pushSpeakerBytes(data, len & ~(size_t)1);
  if (len & 1) {
    gPcmCarryByte  = data[len - 1];
    gPcmCarryValid = true;
  }
}

static void onWebSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED: {
      gWsConnected = true;
      gDropReply   = false;
      resetPcmCarry();
      setAssistantState(STATE_IDLE, "Connected & Ready");
      LOGF("[WS] Connected to ws://%s:%d%s", BACKEND_HOST, BACKEND_PORT, BACKEND_WS_PATH);

      JsonDocument hello;
      hello["type"]        = "hello";
      hello["device_id"]   = DEVICE_ID;
      hello["fw_version"]  = FIRMWARE_VERSION;
      hello["audio_fmt"]   = "pcm_s16le";
      hello["sample_rate"] = SAMPLE_RATE;

      static char helloBuf[256];
      size_t n = serializeJson(hello, helloBuf, sizeof(helloBuf));
      if (n > 0 && n < sizeof(helloBuf)) webSocket.sendTXT(helloBuf, n);
      break;
    }

    case WStype_DISCONNECTED:
      gWsConnected = false;
      xQueueReset(micToNetQueue);
      flushSpeaker();
      setAssistantState(STATE_OFFLINE,
                        (WiFi.status() == WL_CONNECTED) ? "Backend Reconnecting" : "Wi-Fi Offline");
      LOGF("[WS] Disconnected");
      break;

    case WStype_TEXT:
      handleIncomingJson(payload, length);
      break;

    case WStype_BIN:
      enqueueIncomingPcm(payload, length);
      break;

    case WStype_FRAGMENT_BIN_START:
      gFragIsBinary = true;
      enqueueIncomingPcm(payload, length);
      break;

    case WStype_FRAGMENT_TEXT_START:
      gFragIsBinary = false;   // fragmented JSON is not supported
      LOGF("[WS] Fragmented text ignored");
      break;

    case WStype_FRAGMENT:
    case WStype_FRAGMENT_FIN:
      if (gFragIsBinary) enqueueIncomingPcm(payload, length);
      break;

    default:
      break;
  }
}

// ================= NETWORK & BATTERY MONITORS =================
static void updateNetwork(uint32_t now) {
  bool wifiUp = (WiFi.status() == WL_CONNECTED);

  if (wifiUp) {
    if (!gMdnsStarted) {
      if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("kumir", "tcp", BACKEND_PORT);
        gMdnsStarted = true;
        IPAddress ip = WiFi.localIP();
        LOGF("[WiFi] Online IP=%u.%u.%u.%u (%s.local)",
             ip[0], ip[1], ip[2], ip[3], MDNS_HOSTNAME);
      }
    }
    if (!gWsStarted) {
      static char authHdr[160];
      snprintf(authHdr, sizeof(authHdr), "X-Auth-Token: %s", BACKEND_AUTH_TOKEN);
      webSocket.setExtraHeaders(authHdr);
      webSocket.begin(BACKEND_HOST, BACKEND_PORT, BACKEND_WS_PATH);
      webSocket.onEvent(onWebSocketEvent);
      webSocket.setReconnectInterval(3000);
      webSocket.enableHeartbeat(15000, 3000, 2);
      gWsStarted = true;
      setAssistantState(STATE_OFFLINE, "Connecting Backend");
    }
    webSocket.loop();
  } else {
    if (gWsStarted) {
      webSocket.disconnect();
      gWsStarted   = false;
      gWsConnected = false;
      xQueueReset(micToNetQueue);
      flushSpeaker();
    }
    if (gMdnsStarted) {
      MDNS.end();
      gMdnsStarted = false;
    }
    if (gState != STATE_OFFLINE) {
      setAssistantState(STATE_OFFLINE, "Connecting Wi-Fi...");
    }
    if ((uint32_t)(now - gLastWifiTryMs) >= WIFI_RETRY_MS) {
      gLastWifiTryMs = now;
      if (strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0) {
        WiFi.disconnect(false);
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        LOGF("[WiFi] Reconnecting...");
      }
    }
  }
}

static void updateBattery(uint32_t now) {
#if ENABLE_BATTERY_MONITOR
  static bool     sampled = false;
  static uint32_t lastMs  = 0;
  if (sampled && (uint32_t)(now - lastMs) < 5000UL) return;
  sampled = true;
  lastMs  = now;

  uint32_t mvSum = 0;
  for (uint8_t i = 0; i < 8; ++i) {
    mvSum += analogReadMilliVolts(BATTERY_ADC_PIN);
  }
  float pinVolts = ((float)mvSum / 8.0f) / 1000.0f;
  gBatteryVolts  = pinVolts * BATTERY_DIVIDER_RATIO;

  // < 2.5V indicates USB-only power or unconnected divider pin
  if (gBatteryVolts < 2.5f) {
    gBatteryPct = -1;
    return;
  }
  float pct = (gBatteryVolts - 3.30f) * 100.0f / (4.20f - 3.30f);
  if (pct < 0.0f)   pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  gBatteryPct = (int8_t)lroundf(pct);
#else
  (void)now;
#endif
}

// ================= BUTTON, VAD & PWM LED STATE MACHINES =================
static void updateButton(uint32_t now) {
  static bool     rawLast = HIGH;
  static bool     stable  = HIGH;
  static uint32_t debAt   = 0;
  static uint32_t downAt  = 0;

  bool raw = (bool)digitalRead(BUTTON_PIN);
  if (raw != rawLast) { rawLast = raw; debAt = now; }
  if ((uint32_t)(now - debAt) < 30UL || raw == stable) return;

  stable = raw;
  if (stable == LOW) {
    downAt = now;
    return;
  }

  uint32_t heldMs = (uint32_t)(now - downAt);
  if (heldMs >= 800UL) {
    // Long press: Toggle hands-free Auto-VAD mode
    gAutoVad = !gAutoVad;
    prefs.putBool("vad", gAutoVad);
    setStatusLine(gAutoVad ? "Auto-VAD: ON" : "Auto-VAD: OFF (PTT)");
    LOGF("[BTN] Auto-VAD -> %s", gAutoVad ? "ON" : "OFF");
    return;
  }

  // Short press: PTT start/stop, cancel thinking, or barge-in during playback
  if (gState == STATE_LISTENING) {
    stopListeningAndCommit();
  } else if (gState == STATE_THINKING) {
    cancelReply("user_button");
    setAssistantState(STATE_IDLE, "Cancelled");
  } else if (gState == STATE_SPEAKING) {
    cancelReply("barge_in");
    startListening("Barge-in Listen", false);
  } else if (gState == STATE_IDLE) {
    startListening("PTT Listening...", false);
  }
}

// Always read a fresh clock: timestamps set earlier in the same loop() pass are
// newer than a cached "now", and unsigned (now - since) would wrap to ~49 days.
static uint32_t elapsedMs(uint32_t since) {
  return (uint32_t)(millis() - since);
}

static void updateVoiceLogic() {
  // Hands-free Auto-VAD trigger (before ESP-SR WakeNet)
  if (gAutoVad && gState == STATE_IDLE && gWsConnected &&
      elapsedMs(gIdleSinceMs) >= VAD_COOLDOWN_MS &&
      gOnsetRun >= VAD_ONSET_FRAMES) {
    startListening("Voice Detected", true);
  }

  // Active listening: silence, no-speech and hard-timeout monitor
  if (gState == STATE_LISTENING) {
    // Skip the first 300 ms: button noise / speaker tail must not count as speech
    if (elapsedMs(gListenStartMs) >= 300UL && gVoiceRun >= VAD_ONSET_FRAMES) {
      gHeardSpeech = true;
    }
    if (gMicRms >= gStopThr)           gLastVoiceMs = millis();

    bool maxCap = elapsedMs(gListenStartMs) >= MAX_LISTEN_DURATION_MS;
    if (!gHeardSpeech &&
        elapsedMs(gListenStartMs) >= NO_SPEECH_TIMEOUT_MS) {
      sendWsJsonEvent("cancel", "no_speech");
      xQueueReset(micToNetQueue);
      setAssistantState(STATE_IDLE, "No speech");
    } else if (maxCap || (gHeardSpeech &&
               elapsedMs(gLastVoiceMs) >= VAD_SILENCE_TIMEOUT_MS)) {
      stopListeningAndCommit();
    }
  }

  // Anti-deadlock timeout for STATE_THINKING
  if (gState == STATE_THINKING &&
      elapsedMs(gThinkingStartMs) >= THINKING_TIMEOUT_MS) {
    cancelReply("timeout");
    setAssistantState(STATE_IDLE, "Reply Timeout");
    LOGF("[State] THINKING timeout -> IDLE");
  }

  // Return to IDLE once the buffer and playback are finished
  if (gState == STATE_SPEAKING && !gSpkPlaying && !speakerHasPending()) {
    uint32_t quiet = elapsedMs(gLastSpkRxMs);
    if ((gTtsEnded && quiet >= 200UL) || quiet >= SPK_IDLE_FALLBACK_MS) {
      flushSpeaker(); // nothing pending; also keeps the flush mark from going stale
      setAssistantState(STATE_IDLE, nullptr); // keep the transcript visible
    }
  }

  // Pump captured PCM frames out over WebSocket (bounded per loop)
  if (gWsConnected && gState == STATE_LISTENING) {
    flushMicQueueToWs(3);
  }
}

static void updateStatusLed(uint32_t now) {
  if (gLedOverride) {
    if (gLedOverrideUntil != 0 && (int32_t)(now - gLedOverrideUntil) >= 0) {
      gLedOverride = false;
    } else {
      bool on = gLedOverrideBlink ? (((now / 200UL) % 2UL) == 0) : gLedOverrideOn;
      ledcWrite(LED_PIN, on ? gLedOverrideBri : 0);
      return;
    }
  }

  uint8_t duty = 0;
  switch (gState) {
    case STATE_OFFLINE:   duty = (((now / 1000UL) % 2UL) == 0) ? 120 : 0; break;
    case STATE_IDLE:      duty = ((now % 3000UL) < 80UL) ? 90 : 0;        break;
    case STATE_LISTENING: duty = 255;                                     break;
    case STATE_THINKING:  duty = (((now / 150UL) % 2UL) == 0) ? 200 : 0;  break;
    case STATE_SPEAKING:  duty = (((now / 350UL) % 2UL) == 0) ? 180 : 30; break;
    default:              duty = 0;                                       break;
  }
  ledcWrite(LED_PIN, duty);
}

// ================= OLED DISPLAY RENDERER =================
static const char* stateLabel(uint8_t st) {
  switch (st) {
    case STATE_OFFLINE:   return "OFFLINE";
    case STATE_IDLE:      return "IDLE";
    case STATE_LISTENING: return "LISTENING";
    case STATE_THINKING:  return "THINKING";
    case STATE_SPEAKING:  return "SPEAKING";
    default:              return "BOOT";
  }
}

static void renderOled(uint32_t now) {
  if ((uint32_t)(now - gLastOledMs) < OLED_REFRESH_MS) return;
  gLastOledMs = now;

  char statusCopy[STATUS_CAP];
  getStatusLine(statusCopy, sizeof(statusCopy));

  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tr);

  // Top Header Bar (inverted)
  oled.drawBox(0, 0, 128, 12);
  oled.setDrawColor(0);
  oled.drawStr(2, 9, "KUMIR S3");

  char rightInfo[16];
  if (gBatteryPct >= 0) {
    snprintf(rightInfo, sizeof(rightInfo), "%s %d%%", gWsConnected ? "WS" : "--", (int)gBatteryPct);
  } else {
    snprintf(rightInfo, sizeof(rightInfo), "%s USB", gWsConnected ? "WS" : "--");
  }
  oled.drawStr(126 - oled.getStrWidth(rightInfo), 9, rightInfo);
  oled.setDrawColor(1);

  // Center badge: clock while idle (once NTP has synced), else state name
  char badge[12];
  strlcpy(badge, stateLabel(gState), sizeof(badge));
  time_t t = time(nullptr);
  if (gState == STATE_IDLE && t > 1700000000) {
    struct tm tmNow;
    localtime_r(&t, &tmNow);
    strftime(badge, sizeof(badge), "%H:%M", &tmNow);
  }
  oled.setFont(u8g2_font_helvB10_tr);
  oled.drawStr((128 - oled.getStrWidth(badge)) / 2, 28, badge);

  // Live Mic VU Meter Bar (RMS 0..4000 scaled to 116px)
  uint16_t rms = gMicRms;
  int barW = (int)((uint32_t)(rms > 4000 ? 4000 : rms) * 116UL / 4000UL);
  oled.drawRFrame(4, 34, 120, 8, 2);
  if (barW > 0) oled.drawBox(6, 36, barW, 4);

  // Status / Transcript Line: scrolls from the beginning, pauses at the start
  oled.setFont(u8g2_font_6x10_tr);
  int len = (int)strlen(statusCopy);
  int off = 0;
  if (len > 20) {
    int span = len - 20;
    int step = (int)(((uint32_t)(millis() - gStatusSinceMs) / 300UL) % (uint32_t)(span + 9));
    off = constrain(step - 4, 0, span);
  }
  char lineBuf[21];
  strlcpy(lineBuf, statusCopy + off, sizeof(lineBuf));
  oled.drawStr(2, 53, lineBuf);

  // Bottom Footer (max 18 chars = 108 px)
  char foot[24];
  snprintf(foot, sizeof(foot), "%s R1:%d R2:%d V%u",
           gAutoVad ? "VAD" : "PTT", (int)gRelay1State, (int)gRelay2State, (unsigned)gSpeakerVol);
  oled.drawStr(2, 63, foot);

  oled.sendBuffer();
}

// ================= SETUP & MAIN LOOP (CORE 1) =================
void setup() {
  // Relays FIRST, so they reach their saved level as early as possible
  Serial.begin(DEBUG_SERIAL_BAUD);
  loadPersistedStateAndInitRelays();
  LOGF("\n=== %s %s (ID: %s) ===", DEVICE_NAME, FIRMWARE_VERSION, DEVICE_ID);

  // Watchdog must outlast a blocking TCP connect (5 s) in the WebSocket library
  esp_task_wdt_config_t wdtCfg = {
    .timeout_ms     = (uint32_t)((WDT_TIMEOUT_MS) < 10000 ? 10000 : (WDT_TIMEOUT_MS)),
    .idle_core_mask = 0,
    .trigger_panic  = true
  };
  if (esp_task_wdt_reconfigure(&wdtCfg) != ESP_OK) {
    esp_task_wdt_init(&wdtCfg);
  }
  subscribeCurrentTaskToWdt();

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(POWER_ENABLE_PIN, OUTPUT);
  digitalWrite(POWER_ENABLE_PIN, HIGH);
  analogReadResolution(12);

  // Channels 0 and 2 sit on different LEDC timers (0/1 would share one)
  ledcAttachChannel(LED_PIN, 5000, 8, 0);
  ledcWrite(LED_PIN, 0);

  ledcAttachChannel(SERVO_PIN, 50, 14, 2);
  setServoAngle(90);

  // Initialize OLED (setBusClock MUST precede oled.begin())
  Wire.begin(I2C_SDA, I2C_SCL);
  oled.setBusClock(I2C_FREQ);
  oled.begin();
  setAssistantState(STATE_BOOT, "Init Audio I2S...");
  renderOled(millis());

  micToNetQueue = xQueueCreate(MIC_QUEUE_DEPTH + PREROLL_FRAMES, sizeof(AudioChunk));

  gAudioReady = (micToNetQueue != nullptr && initializeSpeakerBuffer() && initializeAudioI2S());
  if (gAudioReady) {
    xTaskCreatePinnedToCore(micCaptureTask,  "MicI2S", 4096, nullptr, 3, &micTaskHandle, 0);
    xTaskCreatePinnedToCore(spkPlaybackTask, "SpkI2S", 4096, nullptr, 4, &spkTaskHandle, 0);
  } else {
    setStatusLine("Audio I2S Init Fail!");
    LOGF("[ERR] Audio subsystem disabled");
  }

  // Non-blocking Wi-Fi Station Startup
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // Eliminates WebSocket audio jitter
  WiFi.setHostname(MDNS_HOSTNAME);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  setenv("TZ", TIMEZONE_POSIX, 1);
  tzset();

  if (strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    setAssistantState(STATE_OFFLINE, "Connecting Wi-Fi...");
  } else {
    setAssistantState(STATE_OFFLINE, "Set config/secrets.h");
  }
  gLastWifiTryMs = millis();
  LOGF("[Boot] Ready on Core %d (Free Heap: %u B, PSRAM: %u B)",
       (int)xPortGetCoreID(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
}

void loop() {
  esp_task_wdt_reset();
  uint32_t now = millis();

  updateNetwork(now);
  now = millis(); // network calls may block; refresh the timestamp
  updateButton(now);
  updateVoiceLogic();
  updateBattery(now);
  updateStatusLed(now);
  renderOled(now);

  vTaskDelay(pdMS_TO_TICKS(5));
}
