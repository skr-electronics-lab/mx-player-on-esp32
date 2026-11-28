#pragma once
#include <Arduino.h>

// =====================================================================
//  MX Player on ESP32 - board configuration
//
//  Same wiring as the verified PixGen32 / NoxBolt NB-32 bench setup, so
//  the same hardware can run either firmware.
// =====================================================================

#define APP_NAME    "MX Player"
#define APP_TAGLINE "Pocket movie player"
#define APP_VERSION "1.2.1"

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

// ---- persistence ----
#define NVS_NS        "mxplayer"
