#pragma once

// =====================================================================
//  MX Player on ESP32 - dark theme
//
//  One palette for the whole app. LVGL screens use the T_* tokens,
//  the raw player overlay uses the RC_* 16-bit equivalents. Changing a
//  colour here changes it everywhere.
// =====================================================================

#include <lvgl.h>
#include <stdint.h>

// ---- palette (RGB, 24-bit) ----
#define MX_BG        0x0D0D0D   // app shell / player panel
#define MX_SURFACE   0x1A1A1A   // cards, header, control bar
#define MX_SURFACE2  0x242424   // pressed state, chips, tracks
#define MX_LINE      0x303030   // 1 px borders / dividers
#define MX_TEXT      0xFFFFFF
#define MX_SUB       0x9E9E9E
#define MX_ACCENT    0x1E88E5   // MX Player blue
#define MX_ACCENT_D  0x1565C0
#define MX_DANGER    0xEF5350

// ---- LVGL colours ----
#define T_BG        lv_color_hex(MX_BG)
#define T_SURFACE   lv_color_hex(MX_SURFACE)
#define T_SURFACE2  lv_color_hex(MX_SURFACE2)
#define T_LINE      lv_color_hex(MX_LINE)
#define T_TEXT      lv_color_hex(MX_TEXT)
#define T_SUB       lv_color_hex(MX_SUB)
#define T_ACCENT    lv_color_hex(MX_ACCENT)
#define T_ACCENT_D  lv_color_hex(MX_ACCENT_D)
#define T_DANGER    lv_color_hex(MX_DANGER)

// ---- 16-bit colours for TFT_eSPI ----
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

static const uint16_t RC_BG      = RGB565(0x0D, 0x0D, 0x0D);
static const uint16_t RC_PANEL   = RGB565(0x1A, 0x1A, 0x1A);
static const uint16_t RC_PANEL2  = RGB565(0x24, 0x24, 0x24);
static const uint16_t RC_LINE    = RGB565(0x30, 0x30, 0x30);
static const uint16_t RC_TEXT    = RGB565(0xFF, 0xFF, 0xFF);
static const uint16_t RC_SUB     = RGB565(0x9E, 0x9E, 0x9E);
static const uint16_t RC_ACCENT  = RGB565(0x1E, 0x88, 0xE5);
static const uint16_t RC_ACCENTD = RGB565(0x15, 0x65, 0xC0);
static const uint16_t RC_TRACK   = RGB565(0x40, 0x40, 0x40);

// ---- geometry shared by both renderers ----
#define HEAD_H   48
#define ROW_H    76
#define THUMB_W  80
#define THUMB_H  60
