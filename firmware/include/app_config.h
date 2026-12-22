#pragma once
#include <Arduino.h>

// =====================================================================
//  MX Player on ESP32 - board configuration
//
//  Two hardware targets share the same player core:
//    default            ESP32-S3 + 2.8" ILI9341 320x240 touch (main build)
//    BOARD_MINI_ST7735  ESP32   + 1.8" ST7735   160x128 encoder/buttons
// =====================================================================

#define APP_NAME    "MX Player"
#define APP_TAGLINE "Pocket movie player"
#define APP_VERSION "1.3.0"

#if defined(BOARD_MINI_ST7735)

// ---- screen: 1.8" ST7735 driven landscape ----
#define SCR_W 160
#define SCR_H 128

// ---- TFT (SPI) ----
#define PIN_TFT_CS    22
#define PIN_TFT_DC    2
#define PIN_TFT_RST   4
#define PIN_TFT_BL    32
#define PIN_SPI_SCLK  18
#define PIN_SPI_MOSI  23
#define PIN_SPI_MISO  19

// ---- microSD: the card slot on the 1.8" module shares the SPI bus ----
#define PIN_SD_CS     5
#define SD_SPI_HZ     2500000
#define SD_SPI_HZ_MIN 1000000

// ---- MAX98357A I2S output ----
#define PIN_I2S_BCLK  14
#define PIN_I2S_LRC   21
#define PIN_I2S_DOUT  33
#define I2S_PORT      I2S_NUM_0
#define AUDIO_MAX_RATE 48000

// ---- controls ----
// EC11 module (pins GND, +, SW, DT, CLK):
//   + -> 3V3, GND -> GND, CLK -> PIN_ENC_A, DT -> PIN_ENC_B, SW -> PIN_ENC_SW
// Encoder only: short press = Select, hold >= 600 ms = Back/Menu.
// Optional extra buttons: Back = 13, Play = 16 (omit MINI_ENCODER_ONLY).
// 3-button build (env mini_buttons): Up = 25, Down = 26, OK = 27,
// each button to GND. Tap OK = Select, hold OK = Back/Menu.
#define PIN_ENC_A     25
#define PIN_ENC_B     26
#define PIN_ENC_SW    27
#define PIN_BTN_UP    25
#define PIN_BTN_DOWN  26
#define PIN_BTN_SEL   27
#define PIN_BTN_BACK  13
#define PIN_BTN_PLAY  16

// ---- video / memory (no PSRAM on a classic ESP32) ----
#define MAX_VIDEO_W     160
#define MAX_VIDEO_H     128
#define JPEG_BUF_SIZE   (28 * 1024)
#define AUDIO_RING_SIZE (12 * 1024)
#define MAX_FILES       64

#else   // ---- ESP32-S3 2.8" build (unchanged) ----

// ---- screen ----
#define SCR_W 320
#define SCR_H 240

// ---- TFT + touch (SPI3 / HSPI, shared bus) ----
#define PIN_TFT_CS    15
#define PIN_TFT_DC    4
#define PIN_TFT_RST   5
#define PIN_TFT_BL    6
#define PIN_SPI_SCLK  18
#define PIN_SPI_MOSI  17
#define PIN_SPI_MISO  16

#define PIN_TOUCH_CS  7
#define PIN_TOUCH_IRQ 8
#define TOUCH_RAW_X_MIN 200
#define TOUCH_RAW_X_MAX 3800
#define TOUCH_RAW_Y_MIN 200
#define TOUCH_RAW_Y_MAX 3800

// ---- microSD (same bus, own CS) ----
// 4 MHz is still ~2x the ~200 KB/s an MJPEG clip needs, and the only rate
// this wiring has survived for minutes under load. 10 and 20 MHz both
// mounted fine but died with CMD13/CMD0 after ~30 s of playback.
#define PIN_SD_CS     9
#define SD_SPI_HZ     4000000
#define SD_SPI_HZ_MIN 1000000

// ---- MAX98357A I2S output ----
#define PIN_I2S_BCLK  39
#define PIN_I2S_LRC   38
#define PIN_I2S_DOUT  40
#define I2S_PORT      I2S_NUM_0
#define AUDIO_MAX_RATE 48000

// ---- buttons ----
#define PIN_BTN_BOOT  0

// ---- video limits ----
#define MAX_VIDEO_W     320
#define MAX_VIDEO_H     240
#define JPEG_BUF_SIZE   (96 * 1024)     // largest frame we accept
#define AUDIO_RING_SIZE (64 * 1024)
#define MAX_FILES        64

#endif

// ---- persistence ----
#define NVS_NS        "mxplayer"
