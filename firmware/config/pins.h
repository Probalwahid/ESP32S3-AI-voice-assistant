// KUMIR firmware V2.01 - GPIO map for MINI ESP32-S3-N16R8
//
// Do not use: 26-32 (flash), 33-37 (octal PSRAM), 19/20 (native USB),
//             43/44 (UART0), 0/3/45/46 (strapping).
#pragma once

// ---------------- INMP441 microphone (L/R pin -> GND = left) ----------------
#define I2S_MIC_BCK    15    // SCK
#define I2S_MIC_WS     16    // WS
#define I2S_MIC_DATA   17    // SD

// ---------------- MAX98357A amplifier (SD -> VDD, GAIN -> GND) ----------------
#define I2S_SPK_BCK    4     // BCLK
#define I2S_SPK_WS     5     // LRC
#define I2S_SPK_DATA   6     // DIN

// ---------------- OLED (I2C) ----------------
#define I2C_SDA        8
#define I2C_SCL        9

// ---------------- Push-to-talk (button to GND, internal pull-up) -------------
#define BUTTON_PIN     21

// ---------------- Optional peripherals: PROVISIONAL, check your board --------
#define LED_PIN          2
#define SERVO_PIN        14
#define GPIO_RELAY1      11
#define GPIO_RELAY2      12
#define POWER_ENABLE_PIN 13   // driven HIGH at boot
#define BATTERY_ADC_PIN  1    // ADC1 (ADC2 conflicts with Wi-Fi)
