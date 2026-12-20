// =====================================================================
//  MX Player on ESP32 - 1.8" ST7735 160x128 mini firmware
//
//  Classic ESP32 (no PSRAM, no touch) + ST7735 160x128 + MAX98357A
//  + onboard microSD + EC11 rotary encoder (or optional buttons).
//
//  Brings full feature parity with the 2.8" ESP32-S3 build:
//   - Cached SD thumbnails (/mxplayer/thumbs/*.rt3) in a 3-slot RAM pool
//   - Full 4-tab settings (Picture / Sound / Playback / System) + NVS
//   - Sort (A-Z / Size / Date), Delete confirm, Resume prompt
//   - Loop, Shuffle, Audio boost (+4 dB), Zoom (FIT / FILL / 1.5x)
//   - PWM brightness + idle screen-off timer + 8 s hang watchdog
//   - Interrupt-driven EC11 quadrature decoding (zero missed detents)
//   - Live volume wheel during playback + full paused control bar
//   - CRC32 USB upload ("put") with 8 KB ACKs + animated receiving UI
// =====================================================================

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <math.h>
#include <lvgl.h>

#include "app_config.h"
#include "theme.h"
#include "AviPlayer.h"
#include "AudioOut.h"
#include "AviThumb.h"

#if defined(BOARD_MINI_ST7735)

// ---------------------------------------------------------------------
//  hardware & core
// ---------------------------------------------------------------------
static TFT_eSPI    tft = TFT_eSPI();
static AviPlayer   player(&tft);
static AudioOut    audio;
static Preferences prefs;

// ---------------------------------------------------------------------
//  layout metrics (160x128)
// ---------------------------------------------------------------------
static const int M_HEAD_H = 18;
static const int M_FOOT_H = 13;
static const int M_ROW_H  = 30;
static const int M_ROWS   = 3;
static const int M_TH_W   = 32;
static const int M_TH_H   = 24;

// ---------------------------------------------------------------------
//  hang watchdog
// ---------------------------------------------------------------------
volatile uint32_t gLoopBeat  = 0;
volatile uint8_t  gLoopPhase = 0;
static volatile bool gWatchdogArmed = false;

static void hangWatchdog(void *) {
    uint32_t lastBeat = 0;
    uint32_t lastChange = millis();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        uint32_t now = millis();
        uint32_t beat = gLoopBeat;
        if (!gWatchdogArmed || beat != lastBeat) {
            lastBeat = beat;
            lastChange = now;
            continue;
        }
        if (now - lastChange >= 8000) {
            Serial.printf("watchdog: loop stalled %lus in phase %u - restarting\n",
                          (unsigned long)((now - lastChange) / 1000), (unsigned)gLoopPhase);
            Serial.flush();
            delay(30);
            ESP.restart();
        }
    }
}

// ---------------------------------------------------------------------
//  persisted settings (NVS namespace "mxplayer")
// ---------------------------------------------------------------------
static uint8_t brightness     = 255;    // 25..255 PWM
static uint8_t volume         = 80;     // 0..100
static bool    loopMode       = false;
static bool    shuffleOn      = false;
static bool    boostOn        = false;
static bool    resumePromptOn = true;
static uint8_t hideSec        = 10;     // 5 / 10 / 20
static uint8_t sleepMin       = 2;      // 1 / 2 / 5 / 10
static bool    sleepOn        = true;
static uint8_t sortMode       = 0;      // 0 A-Z, 1 Size, 2 Date
static uint8_t zoomIdx        = 0;      // 0 FIT, 1 FILL, 2 1.5x
static bool    showHints      = true;   // bottom hint bar (toggle in Menu / Settings)

static uint32_t sdMountedHz   = 0;
static uint32_t lastActivity  = 0;
static bool     screenAsleep  = false;
static bool     pendingCardRecover = false;

static void loadSettings() {
    prefs.begin(NVS_NS, true);
    brightness     = prefs.getUChar("bright", 255);
    volume         = prefs.getUChar("vol", 80);
    loopMode       = prefs.getBool("loop", false);
    shuffleOn      = prefs.getBool("shuf", false);
    boostOn        = prefs.getBool("boost", false);
    resumePromptOn = prefs.getBool("rprompt", true);
    hideSec        = prefs.getUChar("hide", 10);
    sleepMin       = prefs.getUChar("sleep", 2);
    sleepOn        = prefs.getBool("son", true);
    sortMode       = prefs.getUChar("sort", 0);
    zoomIdx        = prefs.getUChar("zoom", 0);
    showHints      = prefs.getBool("hints", true);
    prefs.end();
    if (brightness < 25) brightness = 25;
    if (volume > 100) volume = 100;
    if (hideSec != 5 && hideSec != 10 && hideSec != 20) hideSec = 10;
    if (sleepMin != 1 && sleepMin != 2 && sleepMin != 5 && sleepMin != 10) sleepMin = 2;
    if (sortMode > 2) sortMode = 0;
    if (zoomIdx > 2) zoomIdx = 0;
}

static void saveU8(const char *k, uint8_t v) {
    prefs.begin(NVS_NS, false);
    prefs.putUChar(k, v);
    prefs.end();
}

static void saveBool(const char *k, bool v) {
    prefs.begin(NVS_NS, false);
    prefs.putBool(k, v);
    prefs.end();
}

static uint32_t nameHash(const String &n) {
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < n.length(); i++) {
        h ^= (uint8_t)n[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t loadResume(const String &n) {
    char k[12];
    snprintf(k, sizeof(k), "r%08x", (unsigned)nameHash(n));
    prefs.begin(NVS_NS, true);
    uint32_t v = prefs.getUInt(k, 0);
    prefs.end();
    return v;
}

static void saveResume(const String &n, uint32_t sec) {
    char k[12];
    snprintf(k, sizeof(k), "r%08x", (unsigned)nameHash(n));
    prefs.begin(NVS_NS, false);
    if (sec) prefs.putUInt(k, sec);
    else if (prefs.isKey(k)) prefs.remove(k);
    prefs.end();
}

// ---------------------------------------------------------------------
//  backlight PWM + idle screen-off
// ---------------------------------------------------------------------
static void applyBrightness() {
    ledcWrite(0, screenAsleep ? 0 : brightness);
}

static void noteActivity() { lastActivity = millis(); }

static void screenWake() {
    if (!screenAsleep) return;
    screenAsleep = false;
    lastActivity = millis();
    ledcWrite(0, brightness);
    Serial.println("screen: on");
}

static void screenSleepNow() {
    if (screenAsleep || sleepMin == 0) return;
    screenAsleep = true;
    ledcWrite(0, 0);
    Serial.println("screen: off");
}

static void idleCheck();

// ---------------------------------------------------------------------
//  input: interrupt-driven EC11 encoder + optional buttons
// ---------------------------------------------------------------------
enum Ev { EV_NONE, EV_UP, EV_DOWN, EV_SELECT, EV_BACK, EV_PLAY };

#ifndef MINI_ENC_STEP
#define MINI_ENC_STEP 4
#endif

static volatile uint8_t  encPrev     = 0;
static volatile int8_t   encAcc      = 0;
static volatile int32_t  encDetents  = 0;
static volatile uint32_t encEdges    = 0;
static bool              g_encoder   = false;
static Ev                g_injectedEv = EV_NONE;

static const int8_t ENC_TBL[16] = {
     0, -1,  1,  0,
     1,  0,  0, -1,
    -1,  0,  0,  1,
     0,  1, -1,  0
};

static void IRAM_ATTR encISR() {
    uint8_t cur = (uint8_t)((digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B));
    if (cur == encPrev) return;
    encAcc += ENC_TBL[((encPrev << 2) | cur) & 0x0F];
    encPrev = cur;
    encEdges++;
    if (encAcc >= MINI_ENC_STEP) {
        encAcc = 0;
        encDetents++;
    } else if (encAcc <= -MINI_ENC_STEP) {
        encAcc = 0;
        encDetents--;
    }
}

struct Btn { uint8_t pin; bool last; uint32_t at; };
static Btn bBack{PIN_BTN_BACK, false, 0};
static Btn bPlay{PIN_BTN_PLAY, false, 0};
static Btn bUp{PIN_BTN_UP, false, 0};
static Btn bDown{PIN_BTN_DOWN, false, 0};
static Btn bSel{PIN_BTN_SEL, false, 0};

static bool btnPressed(Btn &b) {
    bool now = digitalRead(b.pin) == LOW;
    uint32_t ms = millis();
    if (now != b.last && ms - b.at > 25) {
        b.at = ms;
        b.last = now;
        if (now) return true;
    }
    return false;
}

static bool     swDown = false;
static bool     swHoldFired = false;
static uint8_t  swLastRaw = HIGH;
static uint32_t swDebounceAt = 0;
static uint32_t swDownAt = 0;

static void inputInit() {
#ifdef MINI_INPUT_ENCODER
    g_encoder = true;
    pinMode(PIN_ENC_A, INPUT_PULLUP);
    pinMode(PIN_ENC_B, INPUT_PULLUP);
    pinMode(PIN_ENC_SW, INPUT_PULLUP);
    encPrev = (uint8_t)((digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B));
    attachInterrupt(digitalPinToInterrupt(PIN_ENC_A), encISR, CHANGE);
    attachInterrupt(digitalPinToInterrupt(PIN_ENC_B), encISR, CHANGE);
    swLastRaw = digitalRead(PIN_ENC_SW);
#ifndef MINI_ENCODER_ONLY
    pinMode(PIN_BTN_BACK, INPUT_PULLUP);
    pinMode(PIN_BTN_PLAY, INPUT_PULLUP);
#endif
#else
    g_encoder = false;
    pinMode(PIN_BTN_UP, INPUT_PULLUP);
    pinMode(PIN_BTN_DOWN, INPUT_PULLUP);
    pinMode(PIN_BTN_SEL, INPUT_PULLUP);
    pinMode(PIN_BTN_BACK, INPUT_PULLUP);
#endif
}

// Short press fires on release (< 550 ms). Hold fires immediately at 550 ms
// so the user feels instant feedback without having to guess when to release.
static Ev pollEncoderSwitch() {
    uint8_t raw = digitalRead(PIN_ENC_SW);
    uint32_t ms = millis();

    if (raw != swLastRaw && (ms - swDebounceAt) >= 25) {
        swDebounceAt = ms;
        swLastRaw = raw;
        if (raw == LOW) {
            swDown = true;
            swHoldFired = false;
            swDownAt = ms;
        } else {
            bool wasShort = swDown && !swHoldFired && (ms - swDownAt >= 20);
            swDown = false;
            swHoldFired = false;
            if (wasShort) return EV_SELECT;
        }
    }

    if (swDown && !swHoldFired && (ms - swDownAt) >= 550) {
        swHoldFired = true;
        return EV_BACK;
    }
    return EV_NONE;
}

static Ev readEventRaw() {
    if (g_injectedEv != EV_NONE) {
        Ev e = g_injectedEv;
        g_injectedEv = EV_NONE;
        return e;
    }
    if (g_encoder) {
        noInterrupts();
        int32_t d = encDetents;
        if (d > 0) encDetents--;
        else if (d < 0) encDetents++;
        interrupts();
        if (d > 0) return EV_DOWN;
        if (d < 0) return EV_UP;

        Ev ev = pollEncoderSwitch();
        if (ev != EV_NONE) return ev;
#ifndef MINI_ENCODER_ONLY
        if (btnPressed(bBack)) return EV_BACK;
        if (btnPressed(bPlay)) return EV_PLAY;
#endif
        return EV_NONE;
    }
    if (btnPressed(bUp)) return EV_UP;
    if (btnPressed(bDown)) return EV_DOWN;
    if (btnPressed(bSel)) return EV_SELECT;
    if (btnPressed(bBack)) return EV_BACK;
    return EV_NONE;
}

static Ev readEvent() {
    Ev e = readEventRaw();
    if (e != EV_NONE) {
        noteActivity();
        if (screenAsleep) {
            screenWake();
            return EV_NONE;   // consume the wake input
        }
    }
    return e;
}

// ---------------------------------------------------------------------
//  library data + 3-slot RAM thumbnail cache (saves ~100 KB on ESP32)
// ---------------------------------------------------------------------
struct Entry {
    String   name;
    uint32_t size = 0;
    uint32_t mtime = 0;
    AviMeta  meta;
};

static Entry files[MAX_FILES];
static int   fileCount    = 0;
static int   currentIndex = -1;

struct ThumbSlot {
    int          fileIdx = -1;
    uint16_t     px[M_TH_W * M_TH_H];
    lv_img_dsc_t dsc;
    bool         valid = false;
};
static ThumbSlot thumbSlots[M_ROWS];

static void clearThumbSlots() {
    for (int i = 0; i < M_ROWS; i++) {
        thumbSlots[i].fileIdx = -1;
        thumbSlots[i].valid = false;
        memset(&thumbSlots[i].dsc, 0, sizeof(lv_img_dsc_t));
    }
}

static const lv_img_dsc_t *thumbForSlot(int slot, int fileIdx) {
    if (slot < 0 || slot >= M_ROWS || fileIdx < 0 || fileIdx >= fileCount) return nullptr;
    ThumbSlot &s = thumbSlots[slot];
    if (s.fileIdx == fileIdx && s.valid) return &s.dsc;

    s.fileIdx = fileIdx;
    s.valid = false;
    Entry &e = files[fileIdx];
    if (!e.meta.ok) return nullptr;

    bool ok = AviThumb::loadCache(e.name.c_str(), e.meta, s.px, M_TH_W, M_TH_H);
    if (!ok) {
        File f = SD.open(("/" + e.name).c_str(), FILE_READ);
        if (f) {
            ok = AviThumb::render(f, e.meta, s.px, M_TH_W, M_TH_H);
            f.close();
        }
        if (ok) AviThumb::saveCache(e.name.c_str(), e.meta, s.px, M_TH_W, M_TH_H);
    }
    if (!ok) return nullptr;

    s.dsc.header.always_zero = 0;
    s.dsc.header.reserved = 0;
    s.dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s.dsc.header.w = M_TH_W;
    s.dsc.header.h = M_TH_H;
    s.dsc.data_size = (uint32_t)M_TH_W * M_TH_H * 2;
    s.dsc.data = (const uint8_t *)s.px;
    s.valid = true;
    return &s.dsc;
}

static bool hasAviSuffix(const String &n) {
    if (n.length() < 4) return false;
    String t = n.substring(n.length() - 4);
    t.toLowerCase();
    return t == ".avi";
}

static bool entryBefore(const Entry &a, const Entry &b) {
    if (sortMode == 1) return a.size > b.size;
    if (sortMode == 2) return a.mtime > b.mtime;
    return a.name.compareTo(b.name) < 0;
}

static void sortEntries() {
    for (int i = 0; i < fileCount - 1; i++)
        for (int j = i + 1; j < fileCount; j++)
            if (entryBefore(files[j], files[i])) {
                Entry t = files[i];
                files[i] = files[j];
                files[j] = t;
            }
    clearThumbSlots();
}

static void scanLibrary() {
    fileCount = 0;
    clearThumbSlots();
    if (!SD.cardSize()) return;

    File dir = SD.open("/");
    if (!dir) return;

    for (File f = dir.openNextFile(); f && fileCount < MAX_FILES; f = dir.openNextFile()) {
        if (!f.isDirectory()) {
            String n = f.name();
            int slash = n.lastIndexOf('/');
            if (slash >= 0) n = n.substring(slash + 1);
            if (hasAviSuffix(n)) {
                files[fileCount].name = n;
                files[fileCount].size = f.size();
                files[fileCount].mtime = (uint32_t)f.getLastWrite();
                AviThumb::probe(f, files[fileCount].meta);
                fileCount++;
            }
        }
        f.close();
    }
    dir.close();
    sortEntries();
}

// Pre-warm on-card thumbnail cache during boot (no RAM retained per file)
static void buildThumbCache(lv_obj_t *bar) {
    if (!SD.exists("/mxplayer/thumbs") || fileCount <= 0) return;
    uint16_t tmp[M_TH_W * M_TH_H];
    for (int i = 0; i < fileCount; i++) {
        Entry &e = files[i];
        if (e.meta.ok && !AviThumb::loadCache(e.name.c_str(), e.meta, tmp, M_TH_W, M_TH_H)) {
            File f = SD.open(("/" + e.name).c_str(), FILE_READ);
            if (f) {
                bool ok = AviThumb::render(f, e.meta, tmp, M_TH_W, M_TH_H);
                f.close();
                if (ok) AviThumb::saveCache(e.name.c_str(), e.meta, tmp, M_TH_W, M_TH_H);
            }
        }
        if (bar) {
            lv_bar_set_value(bar, 35 + (65 * (i + 1)) / fileCount, LV_ANIM_OFF);
            lv_timer_handler();
        }
    }
}

static bool mountSD(bool preferSlow = false) {
    pinMode(PIN_SD_CS, OUTPUT);
    digitalWrite(PIN_SD_CS, HIGH);
    pinMode(PIN_SPI_MISO, INPUT_PULLUP);
    delay(20);

    const uint32_t fastFirst[2] = { SD_SPI_HZ, SD_SPI_HZ_MIN };
    const uint32_t slowOnly[1]  = { SD_SPI_HZ_MIN };
    const uint32_t *rates = preferSlow ? slowOnly : fastFirst;
    const int n = preferSlow ? 1 : 2;
    for (int i = 0; i < n; i++) {
        if (SD.begin(PIN_SD_CS, SPI, rates[i])) {
            sdMountedHz = rates[i];
            Serial.printf("SD ok at %u kHz: %llu MB\n", (unsigned)(rates[i] / 1000),
                          SD.cardSize() / (1024ULL * 1024ULL));
            if (!SD.exists("/mxplayer")) SD.mkdir("/mxplayer");
            if (!SD.exists("/mxplayer/thumbs")) SD.mkdir("/mxplayer/thumbs");
            return true;
        }
        Serial.printf("SD %u kHz failed\n", (unsigned)(rates[i] / 1000));
        SD.end();
        delay(40);
    }
    sdMountedHz = 0;
    return false;
}

static void fmtShortSize(char *out, size_t n, uint32_t bytes) {
    if (bytes >= 1024UL * 1024UL)
        snprintf(out, n, "%.1fM", bytes / (1024.0f * 1024.0f));
    else
        snprintf(out, n, "%uK", (unsigned)(bytes / 1024));
}

static void fmtTime(char *out, size_t n, float sec) {
    if (sec < 0) sec = 0;
    int s = (int)(sec + 0.5f);
    snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

static const char *sortTag() {
    return sortMode == 1 ? "SZ" : sortMode == 2 ? "DT" : "AZ";
}

static const char *sortName() {
    return sortMode == 1 ? "Size" : sortMode == 2 ? "Date" : "A-Z";
}

static const char *zoomName() {
    return zoomIdx == 1 ? "FILL" : zoomIdx == 2 ? "1.5x" : "FIT";
}

// ---------------------------------------------------------------------
//  UI modes & navigation state
// ---------------------------------------------------------------------
enum Mode { M_SPLASH, M_LIBRARY, M_MENU, M_DELETE, M_RESUME, M_SETTINGS, M_MESSAGE, M_PLAYER };
static Mode g_mode = M_SPLASH;

static int  g_sel = 0;
static int  g_top = 0;
static int  g_menuSel = 0;
static int  g_dlgSel = 0;      // 0/1 inside confirm/resume dialogs
static int  g_dlgIdx = -1;
static uint32_t g_resumeSec = 0;

// Settings nav state
static int  g_setTab = 0;      // 0 Pic, 1 Snd, 2 Play, 3 Sys
static int  g_setRow = -1;     // -1 = focused on tab strip, 0..N = item
static bool g_setEdit = false; // editing slider value

static String g_msgTitle;
static String g_msgDetail;
static bool   g_msgRetrySD = false;

// ---------------------------------------------------------------------
//  LVGL helpers
// ---------------------------------------------------------------------
static void dispFlush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *px) {
    uint32_t w = area->x2 - area->x1 + 1;
    uint32_t h = area->y2 - area->y1 + 1;
    tft.startWrite();
    tft.setAddrWindow(area->x1, area->y1, w, h);
    tft.pushColors((uint16_t *)&px->full, w * h, false);
    tft.endWrite();
    lv_disp_flush_ready(drv);
}

static lv_obj_t *mkLabel(lv_obj_t *parent, const char *txt, lv_color_t col,
                         const lv_font_t *font, int x, int y) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void resetScreen() {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, T_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
}

// Crisp 12x12 MX Player logo bitmap in FLASH (zero RAM cost).
// Big-endian RGB565 for LV_COLOR_16_SWAP=1: white play wedge on #1E88E5 badge.
#define _LP  0xC318u  // RC_PANEL  #1A1A1A (0x18C3 byte-swapped)
#define _LA  0x5C1Cu  // RC_ACCENT #1E88E5 (0x1C5C byte-swapped)
#define _LW  0xFFFFu  // white
static const uint16_t mxLogoPx[12 * 12] = {
    _LP,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LP,
    _LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LA,_LA,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LW,_LW,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LW,_LW,_LW,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LW,_LW,_LW,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LW,_LW,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LW,_LW,_LA,_LA,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,
    _LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,
    _LP,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LA,_LP,
};
static const lv_img_dsc_t mxLogoDsc = {
    { LV_IMG_CF_TRUE_COLOR, 0, 0, 12, 12 },
    sizeof(mxLogoPx),
    (const uint8_t *)mxLogoPx
};
static void initMxLogo() {}

static void drawHeader(const char *title, const char *right) {
    initMxLogo();
    lv_obj_t *bar = lv_obj_create(lv_scr_act());
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, SCR_W, M_HEAD_H);
    lv_obj_set_style_bg_color(bar, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(bar, T_LINE, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *logo = lv_img_create(bar);
    lv_img_set_src(logo, &mxLogoDsc);
    lv_obj_align(logo, LV_ALIGN_LEFT_MID, 5, 0);

    lv_obj_t *tl = lv_label_create(bar);
    lv_obj_set_style_text_color(tl, T_TEXT, 0);
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_12, 0);
    lv_label_set_text(tl, title);
    lv_obj_align(tl, LV_ALIGN_LEFT_MID, 21, 0);

    if (right && right[0]) {
        lv_obj_t *r = lv_label_create(bar);
        lv_obj_set_style_text_color(r, T_SUB, 0);
        lv_obj_set_style_text_font(r, &lv_font_montserrat_10, 0);
        lv_label_set_text(r, right);
        lv_obj_align(r, LV_ALIGN_RIGHT_MID, -5, 0);
    }
}

static void drawFooter(const char *txt) {
    if (!showHints || !txt || !txt[0]) return;
    lv_obj_t *f = lv_obj_create(lv_scr_act());
    lv_obj_set_pos(f, 0, SCR_H - M_FOOT_H);
    lv_obj_set_size(f, SCR_W, M_FOOT_H);
    lv_obj_set_style_bg_color(f, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(f, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(f, 1, 0);
    lv_obj_set_style_border_side(f, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(f, T_LINE, 0);
    lv_obj_set_style_radius(f, 0, 0);
    lv_obj_set_style_pad_all(f, 0, 0);
    lv_obj_clear_flag(f, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *l = lv_label_create(f);
    lv_obj_set_style_text_color(l, T_SUB, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
}

static void styleCard(lv_obj_t *obj, bool focused, bool editing = false) {
    lv_obj_set_style_bg_color(obj, focused ? T_SURFACE2 : T_SURFACE, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, editing ? T_ACCENT : (focused ? lv_color_hex(0x3D4654) : T_LINE), 0);
    lv_obj_set_style_border_side(obj, LV_BORDER_SIDE_FULL, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_radius(obj, 5, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);

    // Flat crisp focus bar pill (never bends around rounded card corners)
    if (focused && !editing) {
        lv_obj_t *bar = lv_obj_create(obj);
        lv_obj_set_size(bar, 3, 1);
        lv_obj_set_style_bg_color(bar, T_ACCENT, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 1, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_height(bar, lv_pct(68));
        lv_obj_align(bar, LV_ALIGN_LEFT_MID, 1, 0);
    }
}

// ---------------------------------------------------------------------
//  screens
// ---------------------------------------------------------------------
static lv_obj_t *showSplash() {
    g_mode = M_SPLASH;
    resetScreen();

    lv_obj_t *mark = lv_obj_create(lv_scr_act());
    lv_obj_set_size(mark, 34, 34);
    lv_obj_align(mark, LV_ALIGN_CENTER, 0, -22);
    lv_obj_set_style_radius(mark, 9, 0);
    lv_obj_set_style_bg_color(mark, T_ACCENT, 0);
    lv_obj_set_style_border_width(mark, 0, 0);
    lv_obj_clear_flag(mark, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *mi = lv_label_create(mark);
    lv_label_set_text(mi, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_color(mi, lv_color_hex(0x061018), 0);
    lv_obj_set_style_text_font(mi, &lv_font_montserrat_16, 0);
    lv_obj_center(mi);

    lv_obj_t *name = lv_label_create(lv_scr_act());
    lv_label_set_text(name, APP_NAME);
    lv_obj_set_style_text_color(name, T_TEXT, 0);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_16, 0);
    lv_obj_align(name, LV_ALIGN_CENTER, 0, 12);

    lv_obj_t *sub = lv_label_create(lv_scr_act());
    lv_label_set_text(sub, APP_TAGLINE);
    lv_obj_set_style_text_color(sub, T_SUB, 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_10, 0);
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 29);

    lv_obj_t *bar = lv_bar_create(lv_scr_act());
    lv_obj_set_size(bar, 96, 4);
    lv_obj_align(bar, LV_ALIGN_CENTER, 0, 46);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 15, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, T_ACCENT, LV_PART_INDICATOR);
    lv_refr_now(nullptr);
    return bar;
}

static void buildLibrary() {
    g_mode = M_LIBRARY;
    resetScreen();

    if (fileCount > 0) {
        if (g_sel >= fileCount) g_sel = fileCount - 1;
        if (g_sel < 0) g_sel = 0;
        if (g_sel < g_top) g_top = g_sel;
        if (g_sel >= g_top + M_ROWS) g_top = g_sel - M_ROWS + 1;
    } else {
        g_sel = 0;
        g_top = 0;
    }

    char right[24];
    snprintf(right, sizeof(right), "%d | %s", fileCount, sortTag());
    drawHeader(APP_NAME, right);

    if (fileCount == 0) {
        lv_obj_t *ic = lv_label_create(lv_scr_act());
        lv_label_set_text(ic, LV_SYMBOL_VIDEO);
        lv_obj_set_style_text_color(ic, T_LINE, 0);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_20, 0);
        lv_obj_align(ic, LV_ALIGN_CENTER, 0, -18);

        lv_obj_t *t = lv_label_create(lv_scr_act());
        lv_label_set_text(t, "No videos on card");
        lv_obj_set_style_text_color(t, T_TEXT, 0);
        lv_obj_set_style_text_font(t, &lv_font_montserrat_12, 0);
        lv_obj_align(t, LV_ALIGN_CENTER, 0, 8);

        lv_obj_t *s = lv_label_create(lv_scr_act());
        lv_label_set_text(s, "Upload 160x128 .avi files");
        lv_obj_set_style_text_color(s, T_SUB, 0);
        lv_obj_set_style_text_font(s, &lv_font_montserrat_10, 0);
        lv_obj_align(s, LV_ALIGN_CENTER, 0, 24);

        drawFooter(g_encoder ? "Press: Retry  Hold: Menu" : "Sel: Retry  Back: Menu");
        lv_refr_now(nullptr);
        return;
    }

    const bool hasScroll = fileCount > M_ROWS;
    const int rowW = hasScroll ? (SCR_W - 10) : (SCR_W - 6);
    const int rowH = showHints ? M_ROW_H : 34;
    const int cardH = rowH - 2;
    const int startY = showHints ? (M_HEAD_H + 3) : (M_HEAD_H + 4);

    for (int i = 0; i < M_ROWS && (g_top + i) < fileCount; i++) {
        int idx = g_top + i;
        bool active = (idx == g_sel);
        Entry &e = files[idx];

        lv_obj_t *row = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(row, 3, startY + i * rowH);
        lv_obj_set_size(row, rowW, cardH);
        styleCard(row, active);

        // Thumbnail well with crisp spacing from focus bar & border
        lv_obj_t *well = lv_obj_create(row);
        lv_obj_set_pos(well, 6, (cardH - M_TH_H) / 2 - 1);
        lv_obj_set_size(well, M_TH_W, M_TH_H);
        lv_obj_set_style_bg_color(well, T_BG, 0);
        lv_obj_set_style_bg_opa(well, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(well, T_LINE, 0);
        lv_obj_set_style_border_width(well, 1, 0);
        lv_obj_set_style_radius(well, 3, 0);
        lv_obj_set_style_pad_all(well, 0, 0);
        lv_obj_set_style_clip_corner(well, true, 0);
        lv_obj_clear_flag(well, LV_OBJ_FLAG_SCROLLABLE);

        const lv_img_dsc_t *td = thumbForSlot(i, idx);
        if (td) {
            lv_obj_t *img = lv_img_create(well);
            lv_img_set_src(img, td);
            lv_obj_center(img);
        } else {
            lv_obj_t *ph = lv_label_create(well);
            lv_label_set_text(ph, LV_SYMBOL_VIDEO);
            lv_obj_set_style_text_color(ph, T_LINE, 0);
            lv_obj_set_style_text_font(ph, &lv_font_montserrat_12, 0);
            lv_obj_center(ph);
        }

        // Title (scrolls only when selected)
        int textX = 6 + M_TH_W + 6;
        int textW = rowW - textX - 5;
        int titleY = showHints ? 1 : 3;
        int metaY  = showHints ? 15 : 18;
        lv_obj_t *nm = mkLabel(row, e.name.c_str(), T_TEXT, &lv_font_montserrat_12, textX, titleY);
        lv_obj_set_width(nm, textW);
        lv_label_set_long_mode(nm, active ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT);

        // Meta line: ASCII only so Montserrat 10 never draws missing-glyph boxes
        char sz[12], tm[12], meta[40];
        fmtShortSize(sz, sizeof(sz), e.size);
        if (e.meta.durSec > 0 && e.meta.width > 0) {
            fmtTime(tm, sizeof(tm), (float)e.meta.durSec);
            snprintf(meta, sizeof(meta), "%s | %s | %ux%u", sz, tm, e.meta.width, e.meta.height);
        } else if (e.meta.durSec > 0) {
            fmtTime(tm, sizeof(tm), (float)e.meta.durSec);
            snprintf(meta, sizeof(meta), "%s | %s", sz, tm);
        } else {
            snprintf(meta, sizeof(meta), "%s", sz);
        }
        lv_obj_t *ml = mkLabel(row, meta, active ? T_ACCENT : T_SUB, &lv_font_montserrat_10, textX, metaY);
        lv_obj_set_width(ml, textW);
        lv_label_set_long_mode(ml, LV_LABEL_LONG_DOT);
    }

    if (hasScroll) {
        int trackY = startY;
        int trackH = M_ROWS * rowH - 2;
        int thumbH = (trackH * M_ROWS) / fileCount;
        if (thumbH < 12) thumbH = 12;
        int maxTop = fileCount - M_ROWS;
        int thumbY = trackY + ((trackH - thumbH) * g_top) / (maxTop > 0 ? maxTop : 1);

        lv_obj_t *tr = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(tr, SCR_W - 4, trackY);
        lv_obj_set_size(tr, 2, trackH);
        lv_obj_set_style_bg_color(tr, T_LINE, 0);
        lv_obj_set_style_border_width(tr, 0, 0);
        lv_obj_set_style_radius(tr, 1, 0);

        lv_obj_t *th = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(th, SCR_W - 4, thumbY);
        lv_obj_set_size(th, 2, thumbH);
        lv_obj_set_style_bg_color(th, T_ACCENT, 0);
        lv_obj_set_style_border_width(th, 0, 0);
        lv_obj_set_style_radius(th, 1, 0);
    }

    drawFooter(g_encoder ? "Turn | OK | Hold: Menu" : "Up/Dn | OK | Back: Menu");
    lv_refr_now(nullptr);
}

static void buildMessage(const char *title, const char *detail, bool retrySD) {
    g_mode = M_MESSAGE;
    g_msgTitle = title;
    g_msgDetail = detail;
    g_msgRetrySD = retrySD;
    resetScreen();
    drawHeader(APP_NAME, "Notice");

    lv_obj_t *t = lv_label_create(lv_scr_act());
    lv_label_set_text(t, title);
    lv_obj_set_width(t, SCR_W - 16);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(t, T_DANGER, 0);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_12, 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -14);

    lv_obj_t *d = lv_label_create(lv_scr_act());
    lv_label_set_text(d, detail);
    lv_obj_set_width(d, SCR_W - 16);
    lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(d, T_SUB, 0);
    lv_obj_set_style_text_font(d, &lv_font_montserrat_10, 0);
    lv_obj_align(d, LV_ALIGN_CENTER, 0, 10);

    drawFooter(retrySD ? "Press: Retry SD card" : "Press: Continue");
    lv_refr_now(nullptr);
}

// ---------------------------------------------------------------------
//  library menu (Settings / Sort / Delete / Refresh / Close)
// ---------------------------------------------------------------------
static void buildMenu() {
    g_mode = M_MENU;
    resetScreen();
    drawHeader("Menu", "");

    char sortBuf[28], hintBuf[24];
    snprintf(sortBuf, sizeof(sortBuf), "Sort: %s", sortName());
    snprintf(hintBuf, sizeof(hintBuf), "Hints: %s", showHints ? "ON" : "OFF");
    const char *items[6] = {
        "Settings",
        sortBuf,
        hintBuf,
        "Delete clip",
        "Refresh card",
        "Back"
    };

    for (int i = 0; i < 6; i++) {
        bool on = (i == g_menuSel);
        bool dim = (i == 3 && fileCount == 0);
        lv_obj_t *row = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(row, 8, M_HEAD_H + 3 + i * 16);
        lv_obj_set_size(row, SCR_W - 16, 14);
        styleCard(row, on);
        lv_obj_set_style_radius(row, 3, 0);
        mkLabel(row, items[i],
                dim ? T_LINE : (on ? T_TEXT : T_SUB),
                &lv_font_montserrat_10, 8, 1);
    }

    drawFooter("Turn | OK | Hold: Back");
    lv_refr_now(nullptr);
}

// ---------------------------------------------------------------------
//  delete & resume dialogs
// ---------------------------------------------------------------------
static void buildConfirmDlg(bool isResume) {
    g_mode = isResume ? M_RESUME : M_DELETE;
    resetScreen();
    drawHeader(isResume ? "Resume?" : "Delete?", "");

    const char *fname = (g_dlgIdx >= 0 && g_dlgIdx < fileCount) ? files[g_dlgIdx].name.c_str() : "";
    lv_obj_t *card = lv_obj_create(lv_scr_act());
    lv_obj_set_pos(card, 6, M_HEAD_H + 8);
    lv_obj_set_size(card, SCR_W - 12, 78);
    styleCard(card, false);

    lv_obj_t *nm = mkLabel(card, fname, T_TEXT, &lv_font_montserrat_12, 8, 6);
    lv_obj_set_width(nm, SCR_W - 28);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_SCROLL_CIRCULAR);

    char line[40];
    if (isResume) {
        char cur[12], tot[12];
        fmtTime(cur, sizeof(cur), (float)g_resumeSec);
        fmtTime(tot, sizeof(tot), (float)files[g_dlgIdx].meta.durSec);
        snprintf(line, sizeof(line), "From %s of %s", cur, tot);
    } else {
        snprintf(line, sizeof(line), "Remove from SD card?");
    }
    mkLabel(card, line, isResume ? T_ACCENT : T_SUB, &lv_font_montserrat_10, 8, 26);

    const char *lbl0 = isResume ? "Start over" : "Cancel";
    const char *lbl1 = isResume ? "Resume"     : "Delete";

    for (int k = 0; k < 2; k++) {
        bool on = (g_dlgSel == k);
        lv_obj_t *b = lv_obj_create(card);
        lv_obj_set_pos(b, 8 + k * 68, 46);
        lv_obj_set_size(b, 64, 22);
        lv_obj_set_style_bg_color(b, on ? (isResume || k == 0 ? T_ACCENT : T_DANGER) : T_SURFACE2, 0);
        lv_obj_set_style_border_color(b, on ? (isResume || k == 0 ? T_ACCENT : T_DANGER) : T_LINE, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *bl = lv_label_create(b);
        lv_label_set_text(bl, k == 0 ? lbl0 : lbl1);
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(bl, on ? lv_color_hex(0x061018) : T_TEXT, 0);
        lv_obj_center(bl);
    }

    drawFooter("Turn | OK | Hold: Cancel");
    lv_refr_now(nullptr);
}

static bool deleteFileAt(int idx) {
    if (idx < 0 || idx >= fileCount) return false;
    String name = files[idx].name;
    bool ok = SD.remove(("/" + name).c_str());
    Serial.printf("delete: %s -> %s\n", name.c_str(), ok ? "ok" : "failed");
    if (ok) {
        AviThumb::removeCache(name.c_str());
        for (int i = idx; i < fileCount - 1; i++) files[i] = files[i + 1];
        fileCount--;
        if (fileCount < 0) fileCount = 0;
        if (g_sel >= fileCount && fileCount > 0) g_sel = fileCount - 1;
        if (currentIndex == idx) currentIndex = -1;
        else if (currentIndex > idx) currentIndex--;
        clearThumbSlots();
    }
    return ok;
}

// ---------------------------------------------------------------------
//  4-tab Settings screen (full parity with ESP32-S3 build)
// ---------------------------------------------------------------------
static int settingsRowCount(int tab) {
    if (tab == 0) return 4;   // Brightness, Hide bar, Zoom, Hints
    if (tab == 1) return 3;   // Volume, Boost, Chime
    if (tab == 2) return 4;   // Loop, Shuffle, Resume, Screen off
    return 4;                 // Card, Version, Heap, Reset
}

static void playChime(uint16_t ms = 220);

static void buildSettings() {
    g_mode = M_SETTINGS;
    resetScreen();

    static const char *TABS[4] = { "Pic", "Snd", "Play", "Sys" };
    drawHeader("Settings", g_setEdit ? "EDIT" : (g_setRow < 0 ? "TABS" : "ITEMS"));

    // Full-width symmetrical tab strip across 154 px (x=3..157)
    const int tabW = 37, tabGap = 2;
    for (int t = 0; t < 4; t++) {
        bool sel = (t == g_setTab);
        bool focus = sel && (g_setRow < 0);
        lv_obj_t *b = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(b, 3 + t * (tabW + tabGap), M_HEAD_H + 3);
        lv_obj_set_size(b, tabW, 16);
        lv_obj_set_style_bg_color(b, sel ? T_ACCENT : T_SURFACE, 0);
        lv_obj_set_style_border_color(b, focus ? T_TEXT : (sel ? T_ACCENT : T_LINE), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_radius(b, 4, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, TABS[t]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(l, sel ? lv_color_hex(0x061018) : T_SUB, 0);
        lv_obj_center(l);
    }

    int count = settingsRowCount(g_setTab);
    int top = 0;
    if (g_setRow >= 3) top = g_setRow - 2;
    const int startY = M_HEAD_H + 23;
    const int rowStep = showHints ? 24 : 27;
    const int rowCardH = showHints ? 21 : 24;

    for (int vi = 0; vi < 3 && (top + vi) < count; vi++) {
        int r = top + vi;
        bool focus = (g_setRow == r);
        bool edit  = focus && g_setEdit;

        lv_obj_t *row = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(row, 3, startY + vi * rowStep);
        lv_obj_set_size(row, SCR_W - 6, rowCardH);
        styleCard(row, focus, edit);

        const char *k = "";
        char v[32] = "";
        int pct = -1;

        if (g_setTab == 0) {
            if (r == 0) { k = "Brightness"; pct = (brightness * 100) / 255; snprintf(v, sizeof(v), "%d%%", pct); }
            else if (r == 1) { k = "Hide bar"; snprintf(v, sizeof(v), "%us", (unsigned)hideSec); }
            else if (r == 2) { k = "Zoom"; snprintf(v, sizeof(v), "%s", zoomName()); }
            else { k = "Hints"; snprintf(v, sizeof(v), "%s", showHints ? "ON" : "OFF"); }
        } else if (g_setTab == 1) {
            if (r == 0) { k = "Volume"; pct = volume; snprintf(v, sizeof(v), "%d%%", pct); }
            else if (r == 1) { k = "Boost +4dB"; snprintf(v, sizeof(v), "%s", boostOn ? "ON" : "OFF"); }
            else { k = "Audio test"; snprintf(v, sizeof(v), "Chime"); }
        } else if (g_setTab == 2) {
            if (r == 0) { k = "Loop"; snprintf(v, sizeof(v), "%s", loopMode ? "ON" : "OFF"); }
            else if (r == 1) { k = "Shuffle"; snprintf(v, sizeof(v), "%s", shuffleOn ? "ON" : "OFF"); }
            else if (r == 2) { k = "Resume ask"; snprintf(v, sizeof(v), "%s", resumePromptOn ? "ON" : "OFF"); }
            else {
                k = "Screen off";
                if (!sleepOn) snprintf(v, sizeof(v), "OFF");
                else snprintf(v, sizeof(v), "%um", (unsigned)sleepMin);
            }
        } else {
            if (r == 0) {
                k = "SD card";
                uint64_t tot = SD.totalBytes();
                uint64_t used = SD.usedBytes();
                uint64_t freeB = tot > used ? tot - used : 0;
                snprintf(v, sizeof(v), "%.1f/%.1fG",
                         freeB / (1024.0 * 1024.0 * 1024.0), tot / (1024.0 * 1024.0 * 1024.0));
            } else if (r == 1) {
                k = "Version";
                snprintf(v, sizeof(v), "%s mini", APP_VERSION);
            } else if (r == 2) {
                k = "Free RAM";
                snprintf(v, sizeof(v), "%u KB", (unsigned)(ESP.getFreeHeap() / 1024));
            } else {
                k = "Defaults";
                snprintf(v, sizeof(v), "Restore");
            }
        }

        lv_obj_t *kl = lv_label_create(row);
        lv_label_set_text(kl, k);
        lv_obj_set_style_text_font(kl, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(kl, (g_setTab == 3 && r == 3) ? T_DANGER : T_TEXT, 0);
        lv_obj_align(kl, LV_ALIGN_LEFT_MID, 8, 0);

        if (pct >= 0) {
            lv_obj_t *bar = lv_bar_create(row);
            lv_obj_set_size(bar, 42, 4);
            lv_obj_align(bar, LV_ALIGN_RIGHT_MID, -34, 0);
            lv_bar_set_range(bar, 0, 100);
            lv_bar_set_value(bar, pct, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(bar, T_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_color(bar, edit ? lv_color_hex(0x64B5F6) : T_ACCENT, LV_PART_INDICATOR);
        }

        lv_obj_t *vl = lv_label_create(row);
        lv_label_set_text(vl, v);
        lv_obj_set_style_text_font(vl, &lv_font_montserrat_10, 0);
        bool accentVal = edit || (strcmp(v, "ON") == 0);
        lv_obj_set_style_text_color(vl, (g_setTab == 3 && r == 3) ? T_DANGER : (accentVal ? T_ACCENT : T_SUB), 0);
        lv_obj_align(vl, LV_ALIGN_RIGHT_MID, -7, 0);
    }

    if (g_setEdit)         drawFooter("Turn: Adjust | OK: Save");
    else if (g_setRow < 0) drawFooter("Turn: Tab | OK | Hold: Exit");
    else                   drawFooter("Turn | OK | Hold: Tabs");
    lv_refr_now(nullptr);
}

static void applyDefaults() {
    brightness = 255; volume = 80;
    loopMode = false; shuffleOn = false; boostOn = false;
    resumePromptOn = true; hideSec = 10; sleepMin = 2; sleepOn = true;
    zoomIdx = 0; sortMode = 0; showHints = true;
    saveU8("bright", brightness); saveU8("vol", volume);
    saveBool("loop", loopMode);   saveBool("shuf", shuffleOn);
    saveBool("boost", boostOn);   saveBool("rprompt", resumePromptOn);
    saveU8("hide", hideSec);      saveU8("sleep", sleepMin);
    saveBool("son", sleepOn);     saveU8("zoom", zoomIdx);
    saveU8("sort", sortMode);     saveBool("hints", showHints);
    applyBrightness();
    audio.setVolume(volume);
    audio.setBoost(boostOn);
    player.setLoop(loopMode);
    sortEntries();
}

static void handleSettingsEvent(Ev e) {
    if (e == EV_NONE) return;
    int count = settingsRowCount(g_setTab);

    if (g_setEdit) {
        if (e == EV_UP || e == EV_DOWN) {
            int dir = (e == EV_DOWN) ? 1 : -1;
            if (g_setTab == 0 && g_setRow == 0) {
                int v = (int)brightness + dir * 20;
                if (v < 25) v = 25;
                if (v > 255) v = 255;
                brightness = (uint8_t)v;
                applyBrightness();
            } else if (g_setTab == 1 && g_setRow == 0) {
                int v = (int)volume + dir * 5;
                if (v < 0) v = 0;
                if (v > 100) v = 100;
                volume = (uint8_t)v;
                audio.setVolume(volume);
            }
            buildSettings();
        } else if (e == EV_SELECT || e == EV_BACK) {
            if (g_setTab == 0 && g_setRow == 0) saveU8("bright", brightness);
            if (g_setTab == 1 && g_setRow == 0) saveU8("vol", volume);
            g_setEdit = false;
            buildSettings();
        }
        return;
    }

    if (g_setRow < 0) {
        if (e == EV_UP)   { g_setTab = (g_setTab + 3) % 4; buildSettings(); }
        if (e == EV_DOWN) { g_setTab = (g_setTab + 1) % 4; buildSettings(); }
        if (e == EV_SELECT) { g_setRow = 0; buildSettings(); }
        if (e == EV_BACK) { buildLibrary(); }
        return;
    }

    if (e == EV_UP)   { if (g_setRow > 0) { g_setRow--; buildSettings(); } return; }
    if (e == EV_DOWN) { if (g_setRow < count - 1) { g_setRow++; buildSettings(); } return; }
    if (e == EV_BACK) { g_setRow = -1; buildSettings(); return; }

    // EV_SELECT on a settings row
    if (g_setTab == 0) {
        if (g_setRow == 0) g_setEdit = true;
        else if (g_setRow == 1) { hideSec = (hideSec == 5) ? 10 : (hideSec == 10) ? 20 : 5; saveU8("hide", hideSec); }
        else if (g_setRow == 2) { zoomIdx = (uint8_t)((zoomIdx + 1) % 3); saveU8("zoom", zoomIdx); }
        else { showHints = !showHints; saveBool("hints", showHints); }
    } else if (g_setTab == 1) {
        if (g_setRow == 0) g_setEdit = true;
        else if (g_setRow == 1) { boostOn = !boostOn; audio.setBoost(boostOn); saveBool("boost", boostOn); }
        else { playChime(240); }
    } else if (g_setTab == 2) {
        if (g_setRow == 0) { loopMode = !loopMode; player.setLoop(loopMode); saveBool("loop", loopMode); }
        else if (g_setRow == 1) { shuffleOn = !shuffleOn; saveBool("shuf", shuffleOn); }
        else if (g_setRow == 2) { resumePromptOn = !resumePromptOn; saveBool("rprompt", resumePromptOn); }
        else {
            if (!sleepOn) { sleepOn = true; sleepMin = 1; }
            else if (sleepMin == 1) sleepMin = 2;
            else if (sleepMin == 2) sleepMin = 5;
            else if (sleepMin == 5) sleepMin = 10;
            else { sleepOn = false; sleepMin = 2; }
            saveBool("son", sleepOn);
            saveU8("sleep", sleepMin);
        }
    } else {
        if (g_setRow == 3) applyDefaults();
    }
    buildSettings();
}

// ---------------------------------------------------------------------
//  player (raw TFT_eSPI rendering, LVGL parked)
// ---------------------------------------------------------------------
enum CtrlBtn { C_BACK = 0, C_PREV, C_PLAY, C_SEEK, C_NEXT, C_ZOOM, C_COUNT };

static bool     pOverlay    = false;
static bool     pPausedBadge = false;
static bool     pScrubbing  = false;
static int      pFocus      = C_PLAY;
static uint32_t pOverlayAt  = 0;
static uint32_t pVolPillAt  = 0;
static int      pTitleScroll = 0;
static int      pTitleW     = 0;
static uint32_t pTitleNext  = 0;

static float zoomScaleFor(uint8_t idx) {
    float w = (float)player.width();
    float h = (float)player.height();
    if (w < 1.0f || h < 1.0f) return 1.0f;
    float rx = (float)SCR_W / w;
    float ry = (float)SCR_H / h;
    float fit = rx < ry ? rx : ry;
    float fill = rx > ry ? rx : ry;
    if (idx == 0) return fit;
    if (idx == 1) return fill;
    return fit * 1.5f;
}

static void drawMiniTitle() {
    const char *nm = (currentIndex >= 0 && currentIndex < fileCount)
                         ? files[currentIndex].name.c_str() : APP_NAME;
    tft.setViewport(18, 0, 136, 17, false);
    tft.fillRect(18, 0, 136, 17, RC_PANEL);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL);
    tft.drawString(nm, 18 - pTitleScroll, 9, 1);
    tft.setTextDatum(TL_DATUM);
    tft.resetViewport();
}

// Crisp drawn geometric player icons (no ugly ASCII ">", "|<", "EX", "Z")
static void mIconBack(int cx, int cy, uint16_t c) {
    tft.drawLine(cx + 2, cy - 4, cx - 2, cy, c);
    tft.drawLine(cx + 3, cy - 4, cx - 1, cy, c);
    tft.drawLine(cx - 2, cy, cx + 2, cy + 4, c);
    tft.drawLine(cx - 1, cy, cx + 3, cy + 4, c);
}

static void mIconPrev(int cx, int cy, uint16_t c) {
    tft.fillRect(cx - 5, cy - 4, 2, 8, c);
    tft.fillTriangle(cx + 4, cy - 4, cx + 4, cy + 4, cx - 2, cy, c);
}

static void mIconNext(int cx, int cy, uint16_t c) {
    tft.fillRect(cx + 3, cy - 4, 2, 8, c);
    tft.fillTriangle(cx - 4, cy - 4, cx - 4, cy + 4, cx + 2, cy, c);
}

static void mIconPlay(int cx, int cy, uint16_t c) {
    tft.fillTriangle(cx - 3, cy - 5, cx - 3, cy + 5, cx + 5, cy, c);
}

static void mIconSeek(int cx, int cy, uint16_t c) {
    tft.fillTriangle(cx - 1, cy - 3, cx - 1, cy + 3, cx - 5, cy, c);
    tft.fillTriangle(cx + 1, cy - 3, cx + 1, cy + 3, cx + 5, cy, c);
}

static void mIconZoom(int cx, int cy, uint16_t c) {
    // Four crisp corner brackets representing fit/fill/zoom
    tft.drawFastHLine(cx - 4, cy - 3, 3, c);
    tft.drawFastVLine(cx - 4, cy - 3, 3, c);
    tft.drawFastHLine(cx + 2, cy - 3, 3, c);
    tft.drawFastVLine(cx + 4, cy - 3, 3, c);
    tft.drawFastHLine(cx - 4, cy + 3, 3, c);
    tft.drawFastVLine(cx - 4, cy + 1, 3, c);
    tft.drawFastHLine(cx + 2, cy + 3, 3, c);
    tft.drawFastVLine(cx + 4, cy + 1, 3, c);
}

static void drawStatusPill(const char *txt) {
    const int pw = 56, ph = 18;
    const int px = (SCR_W - pw) / 2, py = 10;
    tft.fillRoundRect(px, py, pw, ph, 5, RC_PANEL2);
    tft.drawRoundRect(px, py, pw, ph, 5, RC_LINE);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString(txt, SCR_W / 2, py + ph / 2, 1);
    tft.setTextDatum(TL_DATUM);
    pVolPillAt = millis() + 1000;
}

static void drawPlayerOverlay() {
    // Clean full-width top bar (no cramped corner FIT/FILL box)
    tft.fillRect(0, 0, SCR_W, 18, RC_PANEL);
    tft.drawFastHLine(0, 17, SCR_W, RC_LINE);
    mIconBack(9, 8, RC_TEXT);

    const char *nm = (currentIndex >= 0 && currentIndex < fileCount)
                         ? files[currentIndex].name.c_str() : APP_NAME;
    pTitleW = tft.textWidth(nm, 1);
    drawMiniTitle();

    // Bottom bar (82..127)
    tft.fillRect(0, 82, SCR_W, 46, RC_PANEL);
    tft.drawFastHLine(0, 82, SCR_W, RC_LINE);

    // Progress / seek track
    float pos = player.position();
    float dur = player.duration();
    float p = (dur > 0.01f) ? (pos / dur) : 0.0f;
    if (p < 0) p = 0; if (p > 1) p = 1;

    const int bx = 6, bw = SCR_W - 12, by = 89;
    if (pScrubbing) tft.drawRoundRect(bx - 2, by - 3, bw + 4, 10, 3, RC_ACCENT);
    tft.fillRoundRect(bx, by, bw, 4, 2, RC_TRACK);
    int fw = (int)(bw * p);
    if (fw > 2) tft.fillRoundRect(bx, by, fw, 4, 2, RC_ACCENT);
    tft.fillCircle(bx + fw, by + 2, 4, pScrubbing ? RC_ACCENT : RC_TEXT);

    char t1[12], t2[12];
    fmtTime(t1, sizeof(t1), pos);
    fmtTime(t2, sizeof(t2), dur);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(pScrubbing ? RC_ACCENT : RC_SUB, RC_PANEL);
    tft.drawString(pScrubbing ? (String("SEEK ") + t1).c_str() : t1, 6, 100, 1);
    tft.setTextDatum(MR_DATUM);
    tft.setTextColor(RC_SUB, RC_PANEL);
    tft.drawString(t2, SCR_W - 6, 100, 1);
    tft.setTextDatum(TL_DATUM);

    // Control strip (6 vector-icon buttons across 154 px, full symmetrical row)
    const int btnY = 107, btnH = 18, btnW = 24, gap = 2;
    const int startX = 3;
    for (int i = 0; i < C_COUNT; i++) {
        int x = startX + i * (btnW + gap);
        int cx = x + btnW / 2;
        int cy = btnY + btnH / 2;
        bool on = (!pScrubbing && pFocus == i);
        uint16_t bg = on ? RC_ACCENT : (i == C_PLAY ? RC_PANEL2 : RC_BG);
        uint16_t fg = on ? RC_BG : RC_TEXT;
        tft.fillRoundRect(x, btnY, btnW, btnH, 4, bg);
        tft.drawRoundRect(x, btnY, btnW, btnH, 4, on ? RC_ACCENT : RC_LINE);
        switch (i) {
            case C_BACK: mIconBack(cx, cy, fg); break;
            case C_PREV: mIconPrev(cx, cy, fg); break;
            case C_PLAY: mIconPlay(cx + 1, cy, fg); break;
            case C_SEEK: mIconSeek(cx, cy, fg); break;
            case C_NEXT: mIconNext(cx, cy, fg); break;
            case C_ZOOM: mIconZoom(cx, cy, fg); break;
        }
    }
}

static void drawPausedBadge() {
    const int cx = SCR_W / 2, cy = SCR_H / 2;
    tft.fillCircle(cx, cy, 16, RC_PANEL2);
    tft.drawCircle(cx, cy, 16, RC_LINE);
    tft.fillTriangle(cx - 4, cy - 6, cx - 4, cy + 6, cx + 6, cy, RC_TEXT);
    pPausedBadge = true;
}

static void drawVolPill() {
    const int pw = 76, ph = 20;
    const int px = (SCR_W - pw) / 2, py = 10;
    tft.fillRoundRect(px, py, pw, ph, 5, RC_PANEL2);
    tft.drawRoundRect(px, py, pw, ph, 5, RC_LINE);
    char txt[16];
    snprintf(txt, sizeof(txt), "VOL %u%%", (unsigned)volume);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString(txt, SCR_W / 2, py + 7, 1);
    tft.fillRoundRect(px + 8, py + 13, pw - 16, 3, 1, RC_TRACK);
    int fw = ((pw - 16) * volume) / 100;
    if (fw > 1) tft.fillRoundRect(px + 8, py + 13, fw, 3, 1, RC_ACCENT);
    tft.setTextDatum(TL_DATUM);
    pVolPillAt = millis() + 1200;
}

static void savePosition() {
    if (currentIndex < 0 || currentIndex >= fileCount || !player.isOpen()) return;
    float pos = player.position();
    float dur = player.duration();
    if (dur > 1.0f && pos > 3.0f && pos < dur - 5.0f) {
        saveResume(files[currentIndex].name, (uint32_t)pos);
    } else {
        saveResume(files[currentIndex].name, 0);
    }
}

static void showOverlay() {
    if (pPausedBadge) { pPausedBadge = false; player.redraw(); }
    pOverlay = true;
    pScrubbing = false;
    pFocus = C_PLAY;
    pOverlayAt = millis();
    pTitleScroll = 0;
    pTitleNext = millis() + 800;
    drawPlayerOverlay();
}

static void hideOverlayPaused() {
    pOverlay = false;
    pScrubbing = false;
    player.redraw();
    drawPausedBadge();
}

static void resumePlayback() {
    pOverlay = false;
    pScrubbing = false;
    pPausedBadge = false;
    pVolPillAt = 0;
    player.redraw();
    player.play();
}

static void startVideo(int idx, float startAt = 0.0f) {
    if (idx < 0 || idx >= fileCount) return;

    screenWake();
    pOverlay = false;
    pPausedBadge = false;
    pScrubbing = false;
    pVolPillAt = 0;

    // Free LVGL screen objects while playing so classic ESP32 gets maximum
    // contiguous DRAM for audio ring buffer + DMA + video buffers.
    resetScreen();

    // Start audio first on unfragmented DRAM so ring buffer + DMA always succeed.
    bool audioOk = audio.begin(22050, 1);

    String path = "/" + files[idx].name;
    gLoopPhase = 5;
    bool opened = player.open(path.c_str());
    gLoopPhase = 1;
    if (!opened) {
        bool card = player.ioError();
        player.close();
        audio.end();
        const char *err = player.error();
        if (card) {
            pendingCardRecover = true;
            buildMessage("Card read error", "Reseat card and retry", true);
        } else {
            const char *msg = strcmp(err, "unsupported frame size") == 0
                                  ? "Needs 160x128 MJPEG AVI"
                                  : err;
            buildMessage("Cannot play", msg, false);
        }
        return;
    }

    uint32_t wantRate = player.audioRate() ? player.audioRate() : 22050;
    uint8_t wantCh = player.audioChannels() ? player.audioChannels() : 1;
    if (!audioOk || wantRate != 22050 || wantCh != 1) {
        if (!audio.begin(wantRate, wantCh)) {
            Serial.println("audio init failed - continuing silent");
        }
    }
    audio.flush();
    audio.setVolume(volume);
    audio.setBoost(boostOn);

    currentIndex = idx;
    g_sel = idx;
    player.setLoop(loopMode);
    player.setZoom(zoomScaleFor(zoomIdx));
    if (startAt > 0.5f) player.seekTo(startAt);
    player.play();
    g_mode = M_PLAYER;

    Serial.printf("play[%d]: %s %ux%u %.1ffps audio %uHz/%uch %u frames\n",
                  idx, files[idx].name.c_str(), player.width(), player.height(),
                  player.fps(), player.audioRate(), player.audioChannels(),
                  player.frames());

    tft.fillScreen(RC_BG);
    player.tick();
}

static void requestPlay(int idx) {
    if (idx < 0 || idx >= fileCount) return;
    if (resumePromptOn) {
        uint32_t saved = loadResume(files[idx].name);
        uint32_t dur = files[idx].meta.durSec;
        if (saved > 3 && (!dur || saved < dur - 5)) {
            g_dlgIdx = idx;
            g_resumeSec = saved;
            g_dlgSel = 1;  // default to Resume
            buildConfirmDlg(true);
            return;
        }
    }
    startVideo(idx, 0.0f);
}

static void exitPlayer() {
    savePosition();
    pOverlay = false;
    pPausedBadge = false;
    pScrubbing = false;
    pVolPillAt = 0;
    audio.end();
    player.close();
    buildLibrary();
}

static int stepIndex(int dir, bool wrap) {
    if (fileCount <= 0) return -1;
    if (shuffleOn) {
        int n = random(fileCount);
        if (fileCount > 1 && n == currentIndex) n = (n + 1) % fileCount;
        return n;
    }
    int n = currentIndex + dir;
    if (wrap) {
        if (n >= fileCount) n = 0;
        if (n < 0) n = fileCount - 1;
    } else if (n < 0 || n >= fileCount) return -1;
    return n;
}

static void jumpFile(int dir) {
    int n = stepIndex(dir, true);
    if (n < 0) return;
    savePosition();
    audio.end();
    startVideo(n, 0.0f);
}

static void playerLoop() {
    if (player.playing()) {
        gLoopPhase = 2;
        bool ok = player.tick();
        gLoopPhase = 1;
        if (!ok) {
            if (player.ioError()) {
                Serial.println("playback: card read error");
                exitPlayer();
                pendingCardRecover = true;
                buildMessage("Card read error", "Reseat card and retry", true);
                return;
            }
            savePosition();
            int n = loopMode ? stepIndex(+1, true) : stepIndex(+1, false);
            if (n >= 0) { audio.end(); startVideo(n, 0.0f); }
            else exitPlayer();
            return;
        }
        if (pVolPillAt && (int32_t)(millis() - pVolPillAt) >= 0) {
            pVolPillAt = 0;
            player.redraw();
        }
    } else if (pOverlay && !pScrubbing &&
               (millis() - pOverlayAt) > (uint32_t)hideSec * 1000UL) {
        hideOverlayPaused();
    }

    if (pOverlay && pVolPillAt && (int32_t)(millis() - pVolPillAt) >= 0) {
        pVolPillAt = 0;
        player.redraw();
        drawPlayerOverlay();
    }

    // Marquee title inside paused overlay
    if (pOverlay && pTitleW > 132 && (int32_t)(millis() - pTitleNext) >= 0) {
        pTitleScroll += 2;
        if (pTitleScroll > pTitleW + 18) {
            pTitleScroll = 0;
            pTitleNext = millis() + 800;
        } else {
            pTitleNext = millis() + 100;
        }
        drawMiniTitle();
    }

    Ev e = readEvent();
    if (e == EV_NONE) return;

    if (!pOverlay) {
        if (e == EV_BACK) { exitPlayer(); return; }
        if (e == EV_SELECT || e == EV_PLAY) {
            if (player.playing()) { player.pause(); audio.flush(); }
            showOverlay();
            return;
        }
        if (e == EV_UP || e == EV_DOWN) {
            int nv = (int)volume + ((e == EV_DOWN) ? 5 : -5);
            if (nv < 0) nv = 0;
            if (nv > 100) nv = 100;
            volume = (uint8_t)nv;
            audio.setVolume(volume);
            saveU8("vol", volume);
            drawVolPill();
            return;
        }
        return;
    }

    // Overlay is open (player is paused)
    pOverlayAt = millis();

    if (pScrubbing) {
        if (e == EV_UP || e == EV_DOWN) {
            float step = (e == EV_DOWN) ? 5.0f : -5.0f;
            float nt = player.position() + step;
            if (nt < 0) nt = 0;
            if (nt > player.duration()) nt = player.duration();
            player.seekTo(nt);
            if (!player.step()) player.redraw();
            drawPlayerOverlay();
        } else if (e == EV_SELECT || e == EV_BACK) {
            pScrubbing = false;
            drawPlayerOverlay();
        }
        return;
    }

    if (e == EV_BACK) { exitPlayer(); return; }
    if (e == EV_UP)   { pFocus = (pFocus + C_COUNT - 1) % C_COUNT; drawPlayerOverlay(); return; }
    if (e == EV_DOWN) { pFocus = (pFocus + 1) % C_COUNT; drawPlayerOverlay(); return; }
    if (e == EV_PLAY) { resumePlayback(); return; }

    if (e == EV_SELECT) {
        switch (pFocus) {
            case C_BACK: exitPlayer(); break;
            case C_PREV: jumpFile(-1); break;
            case C_PLAY: resumePlayback(); break;
            case C_SEEK: pScrubbing = true; drawPlayerOverlay(); break;
            case C_NEXT: jumpFile(+1); break;
            case C_ZOOM:
                zoomIdx = (uint8_t)((zoomIdx + 1) % 3);
                saveU8("zoom", zoomIdx);
                player.setZoom(zoomScaleFor(zoomIdx));
                player.redraw();
                drawPlayerOverlay();
                drawStatusPill(zoomName());
                break;
        }
    }
}

// ---------------------------------------------------------------------
//  idle check & card recovery
// ---------------------------------------------------------------------
static void idleCheck() {
    if (!sleepOn || !sleepMin || screenAsleep) return;
    if (g_mode == M_PLAYER && player.playing() && !pOverlay) {
        lastActivity = millis();
        return;
    }
    if (millis() - lastActivity > (uint32_t)sleepMin * 60000UL) screenSleepNow();
}

static bool recoverCard() {
    gWatchdogArmed = false;
    Serial.println("sd: recovering");
    SD.end();
    delay(120);
    bool ok = mountSD(sdMountedHz > SD_SPI_HZ_MIN);
    if (ok) {
        scanLibrary();
        buildThumbCache(nullptr);
        buildLibrary();
    }
    gWatchdogArmed = true;
    return ok;
}

// ---------------------------------------------------------------------
//  audio chime self-test
// ---------------------------------------------------------------------
static void playChime(uint16_t ms) {
    bool wasPlaying = (g_mode == M_PLAYER && player.playing());
    if (wasPlaying) return;
    if (!audio.begin(22050, 1)) { Serial.println("chime: audio init failed"); return; }
    audio.setVolume(volume < 30 ? 60 : volume);

    const float step = 2.0f * PI * 523.25f / 22050.0f;
    float ph = 0;
    int16_t buf[256];
    int blocks = (int)((22050L * ms / 1000) / 256);
    int total = blocks * 256;
    for (int b = 0; b < blocks; b++) {
        for (int i = 0; i < 256; i++) {
            float env = 1.0f;
            int at = b * 256 + i;
            if (at < 440) env = at / 440.0f;
            if (at > total - 880) env = (total - at) / 880.0f;
            if (env < 0) env = 0;
            buf[i] = (int16_t)(sinf(ph) * 18000.0f * env);
            ph += step;
            if (ph > 2.0f * PI) ph -= 2.0f * PI;
        }
        audio.writeDirect(buf, 256);
    }
    delay(180);
    audio.end();
    Serial.println("chime: done");
}

// ---------------------------------------------------------------------
//  USB serial upload ("put <size> <crc> <name>") + animated mini card
// ---------------------------------------------------------------------
static File     upFile;
static uint32_t upLeft = 0, upTotal = 0, upLastPrint = 0;
static uint32_t upCrc = 0, upWantCrc = 0, upLastRx = 0, upHideAt = 0;
static String   upName;
static int      upLastPct = -1;
static lv_obj_t *upLayer = nullptr, *upBar = nullptr, *upPct = nullptr;
static lv_obj_t *upBytes = nullptr, *upTitle = nullptr, *upSpin = nullptr;

static uint32_t crc32Update(uint32_t crc, const uint8_t *p, size_t n) {
    // 16-entry nibble table lives in flash (64 bytes), zero RAM cost, 4x faster than bitwise.
    static const uint32_t TBL[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ TBL[crc & 0x0Fu];
        crc = (crc >> 4) ^ TBL[crc & 0x0Fu];
    }
    return ~crc;
}

static void uploadUiClose() {
    if (upLayer) { lv_obj_del(upLayer); upLayer = nullptr; }
    upBar = upPct = upBytes = upTitle = upSpin = nullptr;
}

static void uploadUiOpen(const String &name, uint32_t total) {
    uploadUiClose();
    screenWake();
    upLastPct = -1;
    upHideAt = 0;

    upLayer = lv_obj_create(lv_layer_top());
    lv_obj_set_size(upLayer, SCR_W, SCR_H);
    lv_obj_set_pos(upLayer, 0, 0);
    lv_obj_set_style_bg_color(upLayer, T_BG, 0);
    lv_obj_set_style_bg_opa(upLayer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(upLayer, 0, 0);
    lv_obj_set_style_radius(upLayer, 0, 0);
    lv_obj_clear_flag(upLayer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(upLayer);
    lv_obj_set_size(card, 146, 108);
    lv_obj_center(card);
    styleCard(card, false);

    upSpin = lv_spinner_create(card, 900, 70);
    lv_obj_set_size(upSpin, 22, 22);
    lv_obj_align(upSpin, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_set_style_arc_width(upSpin, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(upSpin, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_arc_width(upSpin, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(upSpin, T_ACCENT, LV_PART_INDICATOR);

    upTitle = lv_label_create(card);
    lv_label_set_text(upTitle, "Receiving video");
    lv_obj_set_style_text_font(upTitle, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(upTitle, T_TEXT, 0);
    lv_obj_align(upTitle, LV_ALIGN_TOP_MID, 0, 32);

    lv_obj_t *fn = lv_label_create(card);
    lv_label_set_text(fn, name.c_str());
    lv_obj_set_width(fn, 130);
    lv_label_set_long_mode(fn, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(fn, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(fn, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(fn, T_SUB, 0);
    lv_obj_align(fn, LV_ALIGN_TOP_MID, 0, 50);

    upBar = lv_bar_create(card);
    lv_obj_set_size(upBar, 122, 5);
    lv_obj_align(upBar, LV_ALIGN_TOP_MID, 0, 68);
    lv_bar_set_range(upBar, 0, 100);
    lv_obj_set_style_bg_color(upBar, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(upBar, T_ACCENT, LV_PART_INDICATOR);

    upPct = lv_label_create(card);
    lv_label_set_text(upPct, "0%");
    lv_obj_set_style_text_font(upPct, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(upPct, T_ACCENT, 0);
    lv_obj_align(upPct, LV_ALIGN_TOP_MID, 0, 77);

    upBytes = lv_label_create(card);
    lv_label_set_text_fmt(upBytes, "0 / %u KB", (unsigned)(total / 1024));
    lv_obj_set_style_text_font(upBytes, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(upBytes, T_SUB, 0);
    lv_obj_align(upBytes, LV_ALIGN_TOP_MID, 0, 92);

    lv_refr_now(nullptr);
}

static uint32_t upLastUiMs = 0;

static void uploadUiUpdate(bool force = false) {
    if (!upLayer || !upBar || !upTotal) return;
    uint32_t now = millis();
    if (!force && (now - upLastUiMs) < 120) return;
    uint32_t got = upTotal - upLeft;
    int pct = (int)((uint64_t)got * 100 / upTotal);
    if (!force && pct == upLastPct) return;
    upLastUiMs = now;
    upLastPct = pct;
    lv_bar_set_value(upBar, pct, LV_ANIM_OFF);
    lv_label_set_text_fmt(upPct, "%d%%", pct);
    lv_label_set_text_fmt(upBytes, "%u / %u KB",
                          (unsigned)(got / 1024), (unsigned)(upTotal / 1024));
    lv_timer_handler();
}

static void uploadUiDone(bool ok, const char *msg) {
    if (!upLayer) return;
    if (upSpin) lv_obj_add_flag(upSpin, LV_OBJ_FLAG_HIDDEN);
    if (upTitle) {
        lv_label_set_text(upTitle, ok ? "Saved to card" : "Upload failed");
        lv_obj_set_style_text_color(upTitle, ok ? lv_color_hex(0x34D399) : T_DANGER, 0);
    }
    if (upBar) {
        lv_bar_set_value(upBar, ok ? 100 : upLastPct, LV_ANIM_OFF);
        if (!ok) lv_obj_set_style_bg_color(upBar, T_DANGER, LV_PART_INDICATOR);
    }
    if (upPct) lv_label_set_text(upPct, ok ? "100%" : "!");
    if (upBytes) lv_label_set_text(upBytes, ok ? "Refreshing..." : (msg ? msg : "Try again"));
    lv_refr_now(nullptr);
    upHideAt = millis() + (ok ? 700 : 1600);
}

static void beginUpload(uint32_t size, uint32_t crc, String name) {
    if (g_mode == M_PLAYER) { Serial.println("ERR busy"); return; }
    if (!size) { Serial.println("ERR size"); return; }

    name.replace("/", "_");
    name.replace("\\", "_");
    name.replace("\t", " ");
    if (!name.endsWith(".avi") && !name.endsWith(".AVI")) name += ".avi";

    uint64_t total = SD.totalBytes();
    uint64_t used = SD.usedBytes();
    uint64_t freeB = total > used ? total - used : 0;
    if (size + 65536ULL > freeB) { Serial.println("ERR space"); return; }

    String path = "/" + name;
    if (SD.exists(path.c_str())) SD.remove(path.c_str());

    upFile = SD.open(path.c_str(), FILE_WRITE);
    if (!upFile) { Serial.println("ERR open"); return; }

    gWatchdogArmed = false;
    upName = name;
    upTotal = size;
    upLeft = size;
    upLastPrint = 0;
    upLastRx = millis();
    upCrc = 0;
    upWantCrc = crc;
    uploadUiOpen(name, size);
    Serial.printf("READY %u\n", (unsigned)size);
}

static void serviceUpload() {
    uint8_t *buf = (uint8_t *)malloc(2048);
    if (!buf) return;

    if (upLeft && millis() - upLastRx > 8000) {
        upFile.close();
        SD.remove(("/" + upName).c_str());
        upLeft = 0;
        upName = "";
        Serial.println("ERR timeout");
        uploadUiDone(false, "Timed out");
        gWatchdogArmed = true;
        free(buf);
        return;
    }

    for (int pass = 0; pass < 16 && upLeft; pass++) {
        size_t avail = Serial.available();
        if (!avail) break;

        size_t want = avail < upLeft ? avail : upLeft;
        if (want > 2048) want = 2048;
        size_t n = Serial.read(buf, want);
        if (!n) break;

        size_t wrote = upFile.write(buf, n);
        if (wrote != n) {
            upFile.close();
            SD.remove(("/" + upName).c_str());
            upLeft = 0;
            Serial.println("ERR write");
            uploadUiDone(false, "Write failed");
            gWatchdogArmed = true;
            free(buf);
            return;
        }

        upLeft -= n;
        upLastRx = millis();
        upCrc = crc32Update(upCrc, buf, n);
        uint32_t got = upTotal - upLeft;
        if (got - upLastPrint >= 8192 || upLeft == 0) {
            upLastPrint = got;
            Serial.printf("P %u\n", (unsigned)got);
        }
    }
    free(buf);
    uploadUiUpdate(upLeft == 0);

    if (upLeft == 0) {
        upFile.close();
        if (upCrc != upWantCrc) {
            SD.remove(("/" + upName).c_str());
            upName = "";
            Serial.println("ERR crc");
            uploadUiDone(false, "Bad checksum");
            gWatchdogArmed = true;
            return;
        }
        uploadUiDone(true, nullptr);
        Serial.printf("OK put %u %s\n", (unsigned)upTotal, upName.c_str());
        upName = "";
        scanLibrary();
        buildLibrary();
        gWatchdogArmed = true;
    }
}

// ---------------------------------------------------------------------
//  serial protocol (full parity with S3 build + mini diagnostics)
// ---------------------------------------------------------------------
static String g_serLine;

static void handleCommand(const String &cmd) {
    uint32_t cardMB = SD.cardSize() ? (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL)) : 0;

    if (cmd == "info") {
        Serial.printf("INFO %s %u %s %u mini\n",
                      ESP.getChipModel(),
                      (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                      APP_VERSION,
                      (unsigned)cardMB);
    } else if (cmd == "ls") {
        uint64_t total = SD.totalBytes();
        uint64_t used = SD.usedBytes();
        uint32_t freeMB = (uint32_t)((total > used ? total - used : 0) / (1024ULL * 1024ULL));
        Serial.printf("LS %d %u %u\n", fileCount, (unsigned)cardMB, (unsigned)freeMB);
        for (int i = 0; i < fileCount; i++)
            Serial.printf("F\t%d\t%u\t%s\n", i, (unsigned)files[i].size, files[i].name.c_str());
        Serial.println("END");
    } else if (cmd == "refresh") {
        scanLibrary();
        buildLibrary();
        Serial.println("OK refresh");
    } else if (cmd.startsWith("rm ")) {
        int i = cmd.substring(3).toInt();
        bool ok = deleteFileAt(i);
        if (g_mode == M_LIBRARY) buildLibrary();
        Serial.printf("OK rm %d %d\n", i, ok ? 1 : 0);
    } else if (cmd.startsWith("put ")) {
        int sp1 = cmd.indexOf(' ', 4);
        int sp2 = sp1 > 0 ? cmd.indexOf(' ', sp1 + 1) : -1;
        if (sp2 < 0) Serial.println("ERR put");
        else {
            uint32_t sz = (uint32_t)cmd.substring(4, sp1).toInt();
            uint32_t crc = (uint32_t)strtoul(cmd.substring(sp1 + 1, sp2).c_str(), nullptr, 10);
            beginUpload(sz, crc, cmd.substring(sp2 + 1));
        }
    } else if (cmd.startsWith("play")) {
        int idx = 0;
        int sp = cmd.indexOf(' ');
        if (sp > 0) idx = cmd.substring(sp + 1).toInt();
        if (g_mode == M_PLAYER) exitPlayer();
        startVideo(idx, 0.0f);
    } else if (cmd == "quit") {
        if (g_mode == M_PLAYER) exitPlayer();
        else if (g_mode != M_LIBRARY) buildLibrary();
        Serial.println("quit -> library");
    } else if (cmd.startsWith("seek ") && g_mode == M_PLAYER) {
        float s = cmd.substring(5).toFloat();
        if (s < 0) s = 0;
        if (s > player.duration()) s = player.duration();
        player.seekTo(s);
        if (!player.playing()) {
            if (!player.step()) player.redraw();
            if (pOverlay) drawPlayerOverlay();
        }
        Serial.printf("seek -> %.1f\n", player.position());
    } else if (cmd == "pause" && g_mode == M_PLAYER) {
        player.pause(); audio.flush(); showOverlay();
        Serial.println("paused");
    } else if (cmd == "resume" && g_mode == M_PLAYER) {
        resumePlayback();
        Serial.println("playing");
    } else if (cmd.startsWith("vol ")) {
        int v = cmd.substring(4).toInt();
        volume = (uint8_t)constrain(v, 0, 100);
        audio.setVolume(volume);
        saveU8("vol", volume);
        Serial.printf("vol=%u\n", (unsigned)volume);
    } else if (cmd.startsWith("bright ")) {
        int b = cmd.substring(7).toInt();
        brightness = (uint8_t)constrain(b, 25, 255);
        applyBrightness();
        saveU8("bright", brightness);
        Serial.printf("bright=%u\n", (unsigned)brightness);
    } else if (cmd == "settings") {
        g_setRow = -1; g_setEdit = false; buildSettings();
        Serial.println("screen: settings");
    } else if (cmd == "library") {
        if (g_mode == M_PLAYER) exitPlayer();
        else buildLibrary();
        Serial.println("screen: library");
    } else if (cmd == "sd") {
        bool ok = recoverCard();
        Serial.printf("sd: %s %u kHz, %d files\n",
                      ok ? "ok" : "fail", (unsigned)(sdMountedHz / 1000), fileCount);
    } else if (cmd == "beep") {
        playChime(280);
    } else if (cmd == "wake") {
        screenWake();
    } else if (cmd == "sleepnow") {
        screenSleepNow();
    } else if (cmd.startsWith("ev ")) {
        String k = cmd.substring(3);
        if (k == "up") g_injectedEv = EV_UP;
        else if (k == "down") g_injectedEv = EV_DOWN;
        else if (k == "sel") g_injectedEv = EV_SELECT;
        else if (k == "back") g_injectedEv = EV_BACK;
        Serial.printf("ev: %s\n", k.c_str());
    } else if (cmd == "hints" || cmd.startsWith("hints ")) {
        if (cmd.endsWith("off")) showHints = false;
        else if (cmd.endsWith("on")) showHints = true;
        saveBool("hints", showHints);
        if (g_mode == M_LIBRARY) buildLibrary();
        else if (g_mode == M_SETTINGS) buildSettings();
        Serial.printf("hints=%s\n", showHints ? "on" : "off");
    } else if (cmd == "stats") {
        audio.dumpStats();
        Serial.printf("player: %s pos=%.1f dur=%.1f fps=%.1f zoom=%s overlay=%d scrub=%d mode=%d\n",
                      player.isOpen() ? "open" : "closed",
                      player.position(), player.duration(), player.measuredFps(),
                      zoomName(), (int)pOverlay, (int)pScrubbing, (int)g_mode);
        Serial.printf("cfg: bright=%u vol=%u boost=%d loop=%d shuf=%d rprompt=%d hide=%us sleep=%d/%um sort=%s\n",
                      (unsigned)brightness, (unsigned)volume, (int)boostOn, (int)loopMode,
                      (int)shuffleOn, (int)resumePromptOn, (unsigned)hideSec,
                      (int)sleepOn, (unsigned)sleepMin, sortName());
        Serial.printf("sd: %u kHz ioerr=%d heap=%u maxblk=%u encEdges=%lu\n",
                      (unsigned)(sdMountedHz / 1000), (int)player.ioError(),
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                      (unsigned long)encEdges);
    }
}

static void pollSerial() {
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n' || c == '\r') {
            g_serLine.trim();
            if (g_serLine.length()) { handleCommand(g_serLine); g_serLine = ""; }
        } else if (g_serLine.length() < 160) {
            g_serLine += c;
        }
    }
}

// ---------------------------------------------------------------------
//  init / setup / loop
// ---------------------------------------------------------------------
static void initDisplay() {
    ledcSetup(0, 5000, 8);
    ledcAttachPin(PIN_TFT_BL, 0);
    ledcWrite(0, 0);

    tft.init();
    tft.setRotation(1);
    tft.fillScreen(RC_BG);
    ledcWrite(0, brightness);
}

static void initLvgl() {
    lv_init();
    static lv_color_t buf1[SCR_W * 12];
    static lv_disp_draw_buf_t drawBuf;
    lv_disp_draw_buf_init(&drawBuf, buf1, nullptr, SCR_W * 12);
    static lv_disp_drv_t dispDrv;
    lv_disp_drv_init(&dispDrv);
    dispDrv.hor_res = SCR_W;
    dispDrv.ver_res = SCR_H;
    dispDrv.flush_cb = dispFlush;
    dispDrv.draw_buf = &drawBuf;
    lv_disp_drv_register(&dispDrv);
}

void setup() {
    Serial.setRxBufferSize(16384);
    Serial.begin(921600);
    delay(150);
    Serial.printf("\n=== %s %s (mini 1.8 ST7735) ===\n", APP_NAME, APP_VERSION);

    xTaskCreatePinnedToCore(hangWatchdog, "wdog", 2560, nullptr, 1, nullptr, 1);

    player.attachAudio(&audio);
    loadSettings();
    audio.setBoost(boostOn);
    audio.setVolume(volume);
    lastActivity = millis();

    initDisplay();
    inputInit();
    initLvgl();

    lv_obj_t *bar = showSplash();

    if (!mountSD()) {
        Serial.println("SD mount failed");
        buildMessage("No SD card", "Insert FAT32 card with .avi files", true);
        gWatchdogArmed = true;
        return;
    }

    lv_bar_set_value(bar, 35, LV_ANIM_OFF);
    lv_timer_handler();

    scanLibrary();
    Serial.printf("clips: %d found\n", fileCount);
    buildThumbCache(bar);

    buildLibrary();
    gWatchdogArmed = true;
}

static void handleMenuEvent(Ev e) {
    if (e == EV_UP)   { g_menuSel = (g_menuSel + 5) % 6; buildMenu(); return; }
    if (e == EV_DOWN) { g_menuSel = (g_menuSel + 1) % 6; buildMenu(); return; }
    if (e == EV_BACK) { buildLibrary(); return; }
    if (e == EV_SELECT) {
        switch (g_menuSel) {
            case 0: g_setTab = 0; g_setRow = -1; g_setEdit = false; buildSettings(); break;
            case 1: sortMode = (uint8_t)((sortMode + 1) % 3); saveU8("sort", sortMode); sortEntries(); buildMenu(); break;
            case 2: showHints = !showHints; saveBool("hints", showHints); buildMenu(); break;
            case 3:
                if (fileCount > 0) { g_dlgIdx = g_sel; g_dlgSel = 0; buildConfirmDlg(false); }
                else buildLibrary();
                break;
            case 4: recoverCard(); break;
            case 5: buildLibrary(); break;
        }
    }
}

void loop() {
    gLoopBeat++;
    gLoopPhase = 7;

    if (upLeft) serviceUpload();
    else pollSerial();

    if (upHideAt && (int32_t)(millis() - upHideAt) >= 0) {
        upHideAt = 0;
        uploadUiClose();
        if (g_mode == M_LIBRARY) buildLibrary();
    }

    idleCheck();

    if (pendingCardRecover && g_mode != M_PLAYER && !upLeft) {
        pendingCardRecover = false;
        if (!recoverCard()) {
            buildMessage("No SD card", "Insert FAT32 card and press to retry", true);
        }
    }

    if (g_mode == M_PLAYER) {
        playerLoop();
        return;
    }

    gLoopPhase = 6;
    lv_timer_handler();

    Ev e = readEvent();
    if (e != EV_NONE) {
        if (g_mode == M_LIBRARY) {
            if (e == EV_UP && g_sel > 0) { g_sel--; buildLibrary(); }
            else if (e == EV_DOWN && g_sel < fileCount - 1) { g_sel++; buildLibrary(); }
            else if (e == EV_SELECT || e == EV_PLAY) {
                if (fileCount > 0) requestPlay(g_sel);
                else recoverCard();
            } else if (e == EV_BACK) { g_menuSel = 0; buildMenu(); }
        } else if (g_mode == M_MENU) {
            handleMenuEvent(e);
        } else if (g_mode == M_SETTINGS) {
            handleSettingsEvent(e);
        } else if (g_mode == M_DELETE) {
            if (e == EV_UP || e == EV_DOWN) { g_dlgSel = 1 - g_dlgSel; buildConfirmDlg(false); }
            else if (e == EV_BACK) buildLibrary();
            else if (e == EV_SELECT) {
                if (g_dlgSel == 1) deleteFileAt(g_dlgIdx);
                buildLibrary();
            }
        } else if (g_mode == M_RESUME) {
            if (e == EV_UP || e == EV_DOWN) { g_dlgSel = 1 - g_dlgSel; buildConfirmDlg(true); }
            else if (e == EV_BACK) buildLibrary();
            else if (e == EV_SELECT) {
                int idx = g_dlgIdx;
                float at = (g_dlgSel == 1) ? (float)g_resumeSec : 0.0f;
                startVideo(idx, at);
            }
        } else if (g_mode == M_MESSAGE) {
            if (e == EV_SELECT || e == EV_BACK) {
                if (g_msgRetrySD) pendingCardRecover = true;
                else buildLibrary();
            }
        }
    }

    gLoopPhase = 1;
    delay(2);
}

#endif // BOARD_MINI_ST7735
