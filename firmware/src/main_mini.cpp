// =====================================================================
//  MX Player on ESP32 - 1.8" ST7735 160x128 mini firmware
//
//  Classic ESP32 (no PSRAM, no touch) + ST7735 160x128 + MAX98357A
//  + microSD module + EC11 rotary encoder, or 3 push buttons (mini_buttons).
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
#include "Uplink.h"
#include <soc/gpio_reg.h>

#if defined(BOARD_MINI_ST7735)

// ---------------------------------------------------------------------
//  hardware & core
// ---------------------------------------------------------------------
static TFT_eSPI    tft = TFT_eSPI();
static AviPlayer   player(&tft);
static AudioOut    audio;
static Preferences prefs;
static Uplink      uplink;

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
static bool     sdReady       = false;  // a card is mounted right now
static uint32_t sdCapHz       = SD_SPI_HZ; // learned SD speed cap (NVS "sdhz")
static uint64_t sdTotalB      = 0;      // cached: f_getfree can be slow
static uint64_t sdFreeB       = 0;
static bool     volDirty      = false;  // volume changed, NVS write pending
static uint32_t lastActivity  = 0;
static bool     screenAsleep  = false;
static bool     pendingCardRecover = false;
static bool     flip180       = false;  // screen turned 180 degrees (default: off)

// Landscape either way round: 1 = normal, 3 = turned 180 degrees.
static inline uint8_t screenRotation() { return flip180 ? 3 : 1; }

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
    flip180        = prefs.getBool("flip", false);
    sdCapHz        = prefs.getUInt("sdhz", SD_SPI_HZ);
    prefs.end();
    if (sdCapHz > SD_SPI_HZ || sdCapHz < SD_SPI_HZ_MIN) sdCapHz = SD_SPI_HZ;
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

// DRAM_ATTR + raw register reads: the ISR is registered IRAM-safe, so it
// can fire while flash cache is off (NVS write). Touching flash then (a
// const table or digitalRead) is a crash.
static DRAM_ATTR const int8_t ENC_TBL[16] = {
     0, -1,  1,  0,
     1,  0,  0, -1,
    -1,  0,  0,  1,
     0,  1, -1,  0
};

static void IRAM_ATTR encISR() {
    const uint32_t in = REG_READ(GPIO_IN_REG);
    uint8_t cur = (uint8_t)((((in >> PIN_ENC_A) & 1u) << 1) | ((in >> PIN_ENC_B) & 1u));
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
#if defined(MINI_INPUT_ENCODER) && !defined(MINI_INPUT_BUTTONS)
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
    // 3-button build: Up / Down / OK, each to GND. Hold OK = Back.
    g_encoder = false;
    pinMode(PIN_BTN_UP, INPUT_PULLUP);
    pinMode(PIN_BTN_DOWN, INPUT_PULLUP);
    pinMode(PIN_BTN_SEL, INPUT_PULLUP);
    swLastRaw = digitalRead(PIN_BTN_SEL);
#endif
}

// Up / Down with auto-repeat: one step on press, then after 420 ms held a
// step every 120 ms, speeding to 60 ms after 1.5 s (long lists, volume).
struct RepBtn { uint8_t pin; bool down; uint32_t edgeAt; uint32_t downAt; uint32_t nextAt; };
static RepBtn rUp{PIN_BTN_UP, false, 0, 0, 0};
static RepBtn rDown{PIN_BTN_DOWN, false, 0, 0, 0};

static bool repPressed(RepBtn &b) {
    bool now = digitalRead(b.pin) == LOW;
    uint32_t ms = millis();
    if (now != b.down && ms - b.edgeAt > 25) {
        b.edgeAt = ms;
        b.down = now;
        if (now) { b.downAt = ms; b.nextAt = ms + 420; return true; }
        return false;
    }
    if (b.down && (int32_t)(ms - b.nextAt) >= 0) {
        b.nextAt = ms + ((ms - b.downAt) > 1500 ? 60 : 120);
        return true;
    }
    return false;
}

// Short press fires on release (< 550 ms). Hold fires immediately at 550 ms
// so the user feels instant feedback without having to guess when to release.
static Ev pollEncoderSwitch() {
    uint8_t raw = digitalRead(g_encoder ? PIN_ENC_SW : PIN_BTN_SEL);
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
    if (repPressed(rUp)) return EV_UP;
    if (repPressed(rDown)) return EV_DOWN;
    return pollEncoderSwitch();        // OK: tap = select, hold = back
}

// Take every queued encoder detent at once (+ = down). Lets fast spins
// move several rows / seconds per redraw instead of lagging behind.
static int drainDetents() {
    if (!g_encoder) return 0;
    noInterrupts();
    int32_t d = encDetents;
    encDetents = 0;
    interrupts();
    return (int)d;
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

// One extra slot over the visible rows, so scrolling by one row reuses the
// two thumbnails still on screen instead of reloading all three from SD.
static const int TH_SLOTS = M_ROWS + 1;
struct ThumbSlot {
    int          fileIdx = -1;
    uint16_t     px[M_TH_W * M_TH_H];
    lv_img_dsc_t dsc;
    bool         valid = false;
    uint32_t     used = 0;
};
static ThumbSlot thumbSlots[TH_SLOTS];
static uint32_t  thumbClock = 0;
static int       g_top = 0;   // first visible library row (declared early for the cache)

static void clearThumbSlots() {
    for (int i = 0; i < TH_SLOTS; i++) {
        thumbSlots[i].fileIdx = -1;
        thumbSlots[i].valid = false;
        thumbSlots[i].used = 0;
        memset(&thumbSlots[i].dsc, 0, sizeof(lv_img_dsc_t));
    }
}

static const lv_img_dsc_t *thumbFor(int fileIdx) {
    if (fileIdx < 0 || fileIdx >= fileCount) return nullptr;
    thumbClock++;
    // hit (a slot that tried and failed is a hit too: do not hammer the card)
    for (int i = 0; i < TH_SLOTS; i++) {
        if (thumbSlots[i].fileIdx == fileIdx) {
            thumbSlots[i].used = thumbClock;
            return thumbSlots[i].valid ? &thumbSlots[i].dsc : nullptr;
        }
    }
    // victim: least recently used slot that is not on screen
    int victim = -1;
    for (int i = 0; i < TH_SLOTS; i++) {
        int f = thumbSlots[i].fileIdx;
        bool visible = f >= g_top && f < g_top + M_ROWS;
        if (visible) continue;
        if (victim < 0 || thumbSlots[i].used < thumbSlots[victim].used) victim = i;
    }
    if (victim < 0) victim = fileIdx % TH_SLOTS;

    ThumbSlot &s = thumbSlots[victim];
    s.fileIdx = fileIdx;
    s.valid = false;
    s.used = thumbClock;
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
    if (!sdReady || !SD.cardSize()) return;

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

static void refreshSdSpace() {
    if (!sdReady) { sdTotalB = sdFreeB = 0; return; }
    sdTotalB = SD.totalBytes();
    uint64_t used = SD.usedBytes();
    sdFreeB = sdTotalB > used ? sdTotalB - used : 0;
}

// ---- SD speed ladder --------------------------------------------------
// Highest rate first, then two steps, then the safe floor. A playback I/O
// error steps the cap down one rung and stores it (NVS "sdhz"), so a bus
// that cannot hold a rate glitches once, recovers, and never tries it again.
static int sdRates(uint32_t *out) {
    const uint32_t cand[4] = { SD_SPI_HZ, SD_SPI_HZ * 2 / 3, SD_SPI_HZ / 2, SD_SPI_HZ_MIN };
    int n = 0;
    uint32_t last = 0xFFFFFFFFu;
    for (int i = 0; i < 4; i++) {
        uint32_t c = cand[i] < SD_SPI_HZ_MIN ? SD_SPI_HZ_MIN : cand[i];
        if (c > sdCapHz || c >= last) continue;
        out[n++] = c;
        last = c;
    }
    if (!n) out[n++] = SD_SPI_HZ_MIN;
    return n;
}

static void sdStepDown(uint32_t fromHz) {
    uint32_t r[4];
    int n = sdRates(r);
    for (int i = 0; i < n; i++) {
        if (r[i] < fromHz) {
            sdCapHz = r[i];
            prefs.begin(NVS_NS, false);
            prefs.putUInt("sdhz", sdCapHz);
            prefs.end();
            Serial.printf("sd: speed cap now %u kHz\n", (unsigned)(sdCapHz / 1000));
            return;
        }
    }
}

// quiet = background hot-plug probe: one attempt, no log spam
static bool mountSD(bool quiet = false) {
    pinMode(PIN_SD_CS, OUTPUT);
    digitalWrite(PIN_SD_CS, HIGH);
    pinMode(PIN_SPI_MISO, INPUT_PULLUP);
    if (!quiet) delay(20);

    uint32_t rates[4];
    int n = sdRates(rates);
    if (quiet) n = 1;
    for (int i = 0; i < n; i++) {
        if (SD.begin(PIN_SD_CS, SPI, rates[i])) {
            sdMountedHz = rates[i];
            sdReady = true;
            Serial.printf("SD ok at %u kHz: %llu MB\n", (unsigned)(rates[i] / 1000),
                          SD.cardSize() / (1024ULL * 1024ULL));
            if (!SD.exists("/mxplayer")) SD.mkdir("/mxplayer");
            if (!SD.exists("/mxplayer/thumbs")) SD.mkdir("/mxplayer/thumbs");
            refreshSdSpace();
            return true;
        }
        if (!quiet) Serial.printf("SD %u kHz failed\n", (unsigned)(rates[i] / 1000));
        SD.end();
        if (!quiet) delay(40);
    }
    sdMountedHz = 0;
    sdReady = false;
    sdTotalB = sdFreeB = 0;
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
enum Mode { M_SPLASH, M_LIBRARY, M_MENU, M_DELETE, M_RESUME, M_SETTINGS, M_MESSAGE, M_PLAYER, M_NOCARD };
static Mode g_mode = M_SPLASH;

static int  g_sel = 0;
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

static void buildNoCard();

static void buildLibrary() {
    if (!sdReady) { buildNoCard(); return; }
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

        drawFooter(g_encoder ? "Press: Retry  Hold: Menu" : "OK: Retry  Hold OK: Menu");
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
        lv_obj_set_style_clip_corner(row, true, 0);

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

        const lv_img_dsc_t *td = thumbFor(idx);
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

        // Title — explicit single-line height prevents LVGL 8 wrapping onto meta row
        int textX = 6 + M_TH_W + 6;
        int textW = rowW - textX - 5;
        int titleY = showHints ? 1 : 3;
        int metaY  = showHints ? 15 : 19;
        lv_obj_t *nm = mkLabel(row, e.name.c_str(), T_TEXT, &lv_font_montserrat_12, textX, titleY);
        lv_obj_set_size(nm, textW, 14);
        lv_label_set_long_mode(nm, active ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT);

        // Meta line: explicit single-line height + ASCII separator (no missing glyphs)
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
        lv_obj_set_size(ml, textW, 11);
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

    drawFooter(g_encoder ? "Turn | OK | Hold: Menu" : "Up/Dn | OK | Hold: Menu");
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
//  no card: hot-plug wait screen. loop() keeps probing the slot and loads
//  the library by itself the moment a card answers - no restart needed.
// ---------------------------------------------------------------------
static void buildNoCard() {
    g_mode = M_NOCARD;
    resetScreen();
    drawHeader(APP_NAME, "No card");

    lv_obj_t *ic = lv_label_create(lv_scr_act());
    lv_label_set_text(ic, LV_SYMBOL_SD_CARD);
    lv_obj_set_style_text_color(ic, T_ACCENT, 0);
    lv_obj_set_style_text_font(ic, &lv_font_montserrat_20, 0);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, M_HEAD_H + 10);

    lv_obj_t *t = lv_label_create(lv_scr_act());
    lv_label_set_text(t, "Insert SD card");
    lv_obj_set_style_text_color(t, T_TEXT, 0);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_12, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, M_HEAD_H + 38);

    lv_obj_t *s = lv_label_create(lv_scr_act());
    lv_label_set_text(s, "FAT32 with .avi files");
    lv_obj_set_style_text_color(s, T_SUB, 0);
    lv_obj_set_style_text_font(s, &lv_font_montserrat_10, 0);
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, M_HEAD_H + 56);

    // small live spinner + "waiting" so it is obvious the slot is watched
    lv_obj_t *sp = lv_spinner_create(lv_scr_act(), 1000, 60);
    lv_obj_set_size(sp, 12, 12);
    lv_obj_set_style_arc_width(sp, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(sp, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_arc_width(sp, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(sp, T_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(sp, LV_ALIGN_TOP_MID, -38, M_HEAD_H + 74);

    lv_obj_t *w = lv_label_create(lv_scr_act());
    lv_label_set_text(w, "Waiting for card");
    lv_obj_set_style_text_color(w, T_SUB, 0);
    lv_obj_set_style_text_font(w, &lv_font_montserrat_10, 0);
    lv_obj_align(w, LV_ALIGN_TOP_MID, 8, M_HEAD_H + 74);

    drawFooter("Auto-detect | Hold: Menu");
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
        lv_obj_set_pos(row, 3, M_HEAD_H + 3 + i * 16);
        lv_obj_set_size(row, SCR_W - 6, 14);
        styleCard(row, on);
        lv_obj_set_style_radius(row, 3, 0);
        mkLabel(row, items[i],
                dim ? T_LINE : (on ? T_TEXT : T_SUB),
                &lv_font_montserrat_10, 8, 1);
    }

    drawFooter(g_encoder ? "Turn | OK | Hold: Back" : "Up/Dn | OK | Hold: Back");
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
    lv_obj_set_size(nm, SCR_W - 28, 15);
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

    drawFooter(g_encoder ? "Turn | OK | Hold: Cancel" : "Up/Dn | OK | Hold: Cancel");
    lv_refr_now(nullptr);
}

static bool deleteFileAt(int idx) {
    if (idx < 0 || idx >= fileCount) return false;
    String name = files[idx].name;
    uint32_t sz = files[idx].size;
    bool ok = SD.remove(("/" + name).c_str());
    Serial.printf("delete: %s -> %s\n", name.c_str(), ok ? "ok" : "failed");
    if (ok) {
        sdFreeB += sz;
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
    if (tab == 0) return 5;   // Brightness, Hide bar, Zoom, Hints, Rotate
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
    const bool scrolls = count > 3;
    const int rowW = scrolls ? SCR_W - 10 : SCR_W - 6;

    if (scrolls) {   // same slim track as the library, so hidden rows are discoverable
        int trackH = 3 * rowStep - (rowStep - rowCardH);
        int thumbH = (trackH * 3) / count;
        int thumbY = startY + ((trackH - thumbH) * top) / (count - 3);
        lv_obj_t *tr = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(tr, SCR_W - 4, startY);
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

    for (int vi = 0; vi < 3 && (top + vi) < count; vi++) {
        int r = top + vi;
        bool focus = (g_setRow == r);
        bool edit  = focus && g_setEdit;

        lv_obj_t *row = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(row, 3, startY + vi * rowStep);
        lv_obj_set_size(row, rowW, rowCardH);
        styleCard(row, focus, edit);

        const char *k = "";
        char v[32] = "";
        int pct = -1;

        if (g_setTab == 0) {
            if (r == 0) { k = "Brightness"; pct = (brightness * 100) / 255; snprintf(v, sizeof(v), "%d%%", pct); }
            else if (r == 1) { k = "Hide bar"; snprintf(v, sizeof(v), "%us", (unsigned)hideSec); }
            else if (r == 2) { k = "Zoom"; snprintf(v, sizeof(v), "%s", zoomName()); }
            else if (r == 3) { k = "Hints"; snprintf(v, sizeof(v), "%s", showHints ? "ON" : "OFF"); }
            else { k = "Rotate 180"; snprintf(v, sizeof(v), "%s", flip180 ? "ON" : "OFF"); }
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
                k = "SD free";
                if (!sdReady) snprintf(v, sizeof(v), "No card");
                else snprintf(v, sizeof(v), "%.1f/%.1fG",
                              sdFreeB / (1024.0 * 1024.0 * 1024.0), sdTotalB / (1024.0 * 1024.0 * 1024.0));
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

    if (g_setEdit)         drawFooter(g_encoder ? "Turn: Adjust | OK: Save" : "Up/Dn: Adjust | OK: Save");
    else if (g_setRow < 0) drawFooter(g_encoder ? "Turn: Tab | OK | Hold: Exit" : "Up/Dn: Tab | OK | Hold: Exit");
    else                   drawFooter(g_encoder ? "Turn | OK | Hold: Tabs" : "Up/Dn | OK | Hold: Tabs");
    lv_refr_now(nullptr);
}

static void applyDefaults() {
    brightness = 255; volume = 80;
    loopMode = false; shuffleOn = false; boostOn = false;
    resumePromptOn = true; hideSec = 10; sleepMin = 2; sleepOn = true;
    zoomIdx = 0; sortMode = 0; showHints = true;
    bool rotChanged = flip180;
    flip180 = false;
    saveU8("bright", brightness); saveU8("vol", volume);
    saveBool("loop", loopMode);   saveBool("shuf", shuffleOn);
    saveBool("boost", boostOn);   saveBool("rprompt", resumePromptOn);
    saveU8("hide", hideSec);      saveU8("sleep", sleepMin);
    saveBool("son", sleepOn);     saveU8("zoom", zoomIdx);
    saveU8("sort", sortMode);     saveBool("hints", showHints);
    saveBool("flip", flip180);
    if (rotChanged) { tft.setRotation(screenRotation()); tft.fillScreen(RC_BG); lv_obj_invalidate(lv_scr_act()); }
    sdCapHz = SD_SPI_HZ;          // forget a learned SD speed cap too
    prefs.begin(NVS_NS, false);
    if (prefs.isKey("sdhz")) prefs.remove("sdhz");
    prefs.end();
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
        else if (g_setRow == 3) { showHints = !showHints; saveBool("hints", showHints); }
        else {
            flip180 = !flip180;
            saveBool("flip", flip180);
            tft.setRotation(screenRotation());
            tft.fillScreen(RC_BG);
            lv_obj_invalidate(lv_scr_act());     // whole UI redraws the new way round
        }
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

// Toasts live in the video band (18..81), never on the title bar, so the
// file name and the toast can no longer overlap.
static void drawStatusPill(const char *txt) {
    const int pw = 56, ph = 18;
    const int px = (SCR_W - pw) / 2, py = 40;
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

    // Bottom panel 82..127, three bands that never share a pixel:
    //   85..95  seek track + knob     97..105 times     108..125 buttons
    tft.fillRect(0, 82, SCR_W, 46, RC_PANEL);
    tft.drawFastHLine(0, 82, SCR_W, RC_LINE);

    float pos = player.position();
    float dur = player.duration();
    float p = (dur > 0.01f) ? (pos / dur) : 0.0f;
    if (p < 0) p = 0;
    if (p > 1) p = 1;

    // track inset by the knob radius so the knob never leaves the panel
    const int bx = 8, bw = SCR_W - 16, by = 88;
    tft.fillRoundRect(bx, by, bw, 4, 2, RC_TRACK);
    int fw = (int)(bw * p);
    if (fw > 2) tft.fillRoundRect(bx, by, fw, 4, 2, RC_ACCENT);
    if (pScrubbing) {
        tft.fillCircle(bx + fw, by + 2, 5, RC_ACCENT);
        tft.fillCircle(bx + fw, by + 2, 2, RC_TEXT);
    } else {
        tft.fillCircle(bx + fw, by + 2, 4, RC_TEXT);
    }

    char t1[12], t2[12];
    fmtTime(t1, sizeof(t1), pos);
    fmtTime(t2, sizeof(t2), dur);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(pScrubbing ? RC_ACCENT : RC_SUB, RC_PANEL);
    tft.drawString(t1, 6, 101, 1);
    if (pScrubbing) {
        tft.setTextDatum(MC_DATUM);
        tft.setTextColor(RC_ACCENT, RC_PANEL);
        tft.drawString(g_encoder ? "TURN TO SEEK" : "UP/DN TO SEEK", SCR_W / 2, 101, 1);
    }
    tft.setTextDatum(MR_DATUM);
    tft.setTextColor(RC_SUB, RC_PANEL);
    tft.drawString(t2, SCR_W - 6, 101, 1);
    tft.setTextDatum(TL_DATUM);

    // Control strip (6 vector-icon buttons across 154 px, full symmetrical row)
    const int btnY = 108, btnH = 18, btnW = 24, gap = 2;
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

// Info pill: volume on top, playback progress below. Turning the knob is
// the only way to see where you are without pausing, so it shows both.
//   py+4..py+12 "VOL n%" + volume bar | py+18 progress bar | py+25..33 times
static void drawVolPill() {
    const int pw = 132, ph = 38;
    const int px = (SCR_W - pw) / 2, py = 4;
    // While video runs, every frame repaints the panel; the hole makes the
    // decoder skip this rectangle so the pill is actually visible.
    if (!pOverlay) player.setOsdHole(px, py, pw, ph);
    tft.fillRoundRect(px, py, pw, ph, 6, RC_PANEL2);
    tft.drawRoundRect(px, py, pw, ph, 6, RC_LINE);

    char txt[16];
    snprintf(txt, sizeof(txt), "VOL %u%%", (unsigned)volume);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString(txt, px + 7, py + 8, 1);
    const int vx = px + 58, vw = pw - 58 - 8;
    tft.fillRoundRect(vx, py + 7, vw, 3, 1, RC_TRACK);
    int vf = (vw * volume) / 100;
    if (vf > 1) tft.fillRoundRect(vx, py + 7, vf, 3, 1, RC_ACCENT);

    float pos = player.position(), dur = player.duration();
    float p = dur > 0.01f ? pos / dur : 0.0f;
    if (p < 0) p = 0;
    if (p > 1) p = 1;
    const int bx = px + 7, bw = pw - 14;
    tft.fillRoundRect(bx, py + 17, bw, 3, 1, RC_TRACK);
    int pf = (int)(bw * p);
    if (pf > 1) tft.fillRoundRect(bx, py + 17, pf, 3, 1, RC_TEXT);

    char t1[12], t2[12];
    fmtTime(t1, sizeof(t1), pos);
    fmtTime(t2, sizeof(t2), dur);
    tft.setTextColor(RC_SUB, RC_PANEL2);
    tft.drawString(t1, bx, py + 29, 1);
    tft.setTextDatum(MR_DATUM);
    tft.drawString(t2, bx + bw, py + 29, 1);
    tft.setTextDatum(TL_DATUM);
    pVolPillAt = millis() + 1500;
}

static void drawPausedBadge();
static void drawPlayerOverlay();

static void flushVolume() {
    if (volDirty) { saveU8("vol", volume); volDirty = false; }
}

// Pill / toast timed out: give the pixels back to the video and repaint
// whatever chrome belongs there.
static void expirePill() {
    pVolPillAt = 0;
    player.clearOsdHole();
    flushVolume();
    if (!player.isOpen()) return;
    if (player.playing() && !pOverlay) return;    // next frame repaints it
    player.redraw();
    if (pOverlay) drawPlayerOverlay();
    else if (pPausedBadge) drawPausedBadge();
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
    bool hadPill = pVolPillAt != 0;   // part of it sits in the video band
    player.clearOsdHole();
    pVolPillAt = 0;
    flushVolume();
    if (pPausedBadge || hadPill) { pPausedBadge = false; player.redraw(); }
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
    player.clearOsdHole();
    player.redraw();
    player.play();
}

// Opening a long clip reads its whole index; show something meanwhile so a
// press never looks ignored.
static void drawLoading(const char *name) {
    tft.fillScreen(RC_BG);
    const int cx = SCR_W / 2, cy = SCR_H / 2 - 8;
    tft.fillRoundRect(cx - 14, cy - 14, 28, 28, 7, RC_ACCENT);
    tft.fillTriangle(cx - 4, cy - 7, cx - 4, cy + 7, cx + 7, cy, RC_BG);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_BG);
    tft.drawString("Loading", cx, cy + 26, 2);
    String n = name;
    if (tft.textWidth(n, 1) > SCR_W - 12) {
        while (n.length() > 3 && tft.textWidth(n + "..", 1) > SCR_W - 12) n.remove(n.length() - 1);
        n += "..";
    }
    tft.setTextColor(RC_SUB, RC_BG);
    tft.drawString(n, cx, cy + 44, 1);
    tft.setTextDatum(TL_DATUM);
}

static void startVideo(int idx, float startAt = 0.0f) {
    if (idx < 0 || idx >= fileCount) return;

    screenWake();
    pOverlay = false;
    pPausedBadge = false;
    pScrubbing = false;
    pVolPillAt = 0;
    player.clearOsdHole();

    // Free LVGL screen objects while playing so classic ESP32 gets maximum
    // contiguous DRAM for audio ring buffer + DMA + video buffers.
    resetScreen();
    drawLoading(files[idx].name.c_str());

    // Start audio first on unfragmented DRAM so ring buffer + DMA always succeed.
    bool audioOk = audio.begin(22050, 1);

    String path = "/" + files[idx].name;
    gLoopPhase = 5;
    bool opened = player.open(path.c_str());
    if (!opened && player.ioError()) {
        // Retry once after a brief pause in case the shared SPI bus glitched.
        delay(60);
        player.close();
        opened = player.open(path.c_str());
    }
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
    flushVolume();
    pOverlay = false;
    pPausedBadge = false;
    pScrubbing = false;
    pVolPillAt = 0;
    player.clearOsdHole();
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
    audio.flush();          // keep I2S + ring alive: no re-install, no heap churn
    startVideo(n, 0.0f);
}

static void onCardLost();

// A read error mid-clip is usually the bus, not the card: step the SD clock
// down, remount, and carry on from where it stopped. Bounded to 3 tries in
// 30 s so a really dead card still ends up on the error / no-card screen.
static uint32_t ioWin = 0;
static uint8_t  ioTries = 0;

static bool recoverPlayback() {
    if (currentIndex < 0 || currentIndex >= fileCount) return false;
    uint32_t now = millis();
    if (now - ioWin > 30000) { ioWin = now; ioTries = 0; }
    if (++ioTries > 3) return false;

    int idx = currentIndex;
    String name = files[idx].name;
    float at = player.position() - 1.0f;
    if (at < 0) at = 0;
    Serial.printf("playback: card error at %.1f s (%u kHz) - recovering\n",
                  at, (unsigned)(sdMountedHz / 1000));

    gWatchdogArmed = false;
    player.close();
    audio.flush();
    sdStepDown(sdMountedHz);
    SD.end();
    sdReady = false;
    delay(150);
    bool ok = mountSD();
    gWatchdogArmed = true;
    if (!ok || !SD.exists(("/" + name).c_str())) return false;
    startVideo(idx, at);
    return g_mode == M_PLAYER;
}

static void playerLoop() {
    if (player.playing()) {
        gLoopPhase = 2;
        bool ok = player.tick();
        gLoopPhase = 1;
        if (!ok) {
            if (player.ioError()) {
                savePosition();                 // resume point survives whatever follows
                if (recoverPlayback()) return;
                if (g_mode == M_PLAYER) exitPlayer();
                if (!sdReady) onCardLost();     // card is gone: hot-plug screen
                else if (g_mode == M_LIBRARY) {
                    pendingCardRecover = true;
                    buildMessage("Card read error", "Reseat card and retry", true);
                }
                return;
            }
            savePosition();
            int n = loopMode ? stepIndex(+1, true) : stepIndex(+1, false);
            if (n >= 0) { audio.flush(); startVideo(n, 0.0f); }
            else exitPlayer();
            return;
        }
    } else if (pOverlay && !pScrubbing &&
               (millis() - pOverlayAt) > (uint32_t)hideSec * 1000UL) {
        hideOverlayPaused();
    }

    if (pVolPillAt && (int32_t)(millis() - pVolPillAt) >= 0) expirePill();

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
            int steps = ((e == EV_DOWN) ? 1 : -1) + drainDetents();
            if (!g_encoder) steps = -steps;          // Up button = louder
            int nv = (int)volume + steps * 5;
            if (nv < 0) nv = 0;
            if (nv > 100) nv = 100;
            volume = (uint8_t)nv;
            audio.setVolume(volume);
            volDirty = true;        // written to NVS when the pill closes
            drawVolPill();
            return;
        }
        return;
    }

    // Overlay is open (player is paused)
    pOverlayAt = millis();

    if (pScrubbing) {
        if (e == EV_UP || e == EV_DOWN) {
            // Accelerating scrub: quick turns grow the step 5 s -> 10 s -> 30 s,
            // and every detent queued while the last frame decoded counts.
            static uint32_t lastScrubMs = 0;
            static int streak = 0;
            uint32_t now = millis();
            streak = (now - lastScrubMs < 220) ? streak + 1 : 0;
            lastScrubMs = now;
            float unit = streak >= 10 ? 30.0f : streak >= 4 ? 10.0f : 5.0f;
            int steps = ((e == EV_DOWN) ? 1 : -1) + drainDetents();
            if (!g_encoder) steps = -steps;          // Up button = forward
            float step = unit * steps;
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

// Card answered: build the library (thumbnail cache on the card means this
// is quick after the first time) and show it.
static void onCardMounted() {
    gWatchdogArmed = false;
    screenWake();
    noteActivity();
    scanLibrary();
    Serial.printf("clips: %d found\n", fileCount);
    buildThumbCache(nullptr);
    if (g_sel >= fileCount) g_sel = fileCount ? fileCount - 1 : 0;
    g_top = 0;
    buildLibrary();
    Serial.printf("CARD 1 %d\n", fileCount);   // unsolicited: the browser refreshes its list
    gWatchdogArmed = true;
}

// Card gone: drop everything that points at it and wait for a new one.
static void onCardLost() {
    Serial.println("sd: card removed");
    SD.end();
    sdReady = false;
    sdMountedHz = 0;
    sdTotalB = sdFreeB = 0;
    fileCount = 0;
    currentIndex = -1;
    clearThumbSlots();
    Serial.println("CARD 0");                   // unsolicited: the browser greys its list
    if (g_mode != M_PLAYER) buildNoCard();
}

static bool recoverCard() {
    gWatchdogArmed = false;
    Serial.println("sd: recovering");
    SD.end();
    sdReady = false;
    delay(120);
    bool ok = mountSD();
    if (ok) onCardMounted();
    else onCardLost();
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
//  USB serial upload (Uplink) + animated receiving card
// ---------------------------------------------------------------------
static uint32_t upHideAt = 0;
static int      upLastPct = -1;
static bool     upLibDirty = false;     // library changed under an upload
static lv_obj_t *upLayer = nullptr, *upBar = nullptr, *upPct = nullptr;
static lv_obj_t *upBytes = nullptr, *upTitle = nullptr, *upSpin = nullptr;

static void uploadUiClose() {
    if (upLayer) { lv_obj_del(upLayer); upLayer = nullptr; }
    upBar = upPct = upBytes = upTitle = upSpin = nullptr;
}

static void upOnOpen(const String &name, uint32_t total) {
    uploadUiClose();
    screenWake();
    noteActivity();
    upLastPct = -1;
    upHideAt = 0;
    gWatchdogArmed = false;   // card writes can block longer than a loop pass

    upLayer = lv_obj_create(lv_layer_top());
    lv_obj_set_size(upLayer, SCR_W, SCR_H);
    lv_obj_set_pos(upLayer, 0, 0);
    lv_obj_set_style_bg_color(upLayer, T_BG, 0);
    lv_obj_set_style_bg_opa(upLayer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(upLayer, 0, 0);
    lv_obj_set_style_radius(upLayer, 0, 0);
    lv_obj_set_style_pad_all(upLayer, 0, 0);
    lv_obj_clear_flag(upLayer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(upLayer);
    lv_obj_set_size(card, 148, 112);
    lv_obj_center(card);
    styleCard(card, false);

    // Vertical bands inside the 112 px card (no two share pixels):
    //   6..26 spinner | 30..45 title | 48..59 file | 66..71 bar
    //   76..91 percent + ETA | 94..105 size + speed
    upSpin = lv_spinner_create(card, 900, 70);
    lv_obj_set_size(upSpin, 20, 20);
    lv_obj_align(upSpin, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_set_style_arc_width(upSpin, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(upSpin, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_arc_width(upSpin, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(upSpin, T_ACCENT, LV_PART_INDICATOR);

    upTitle = lv_label_create(card);
    lv_label_set_text(upTitle, "Receiving video");
    lv_obj_set_style_text_font(upTitle, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(upTitle, T_TEXT, 0);
    lv_obj_align(upTitle, LV_ALIGN_TOP_MID, 0, 30);

    lv_obj_t *fn = lv_label_create(card);
    lv_label_set_text(fn, name.c_str());
    lv_obj_set_size(fn, 132, 12);
    lv_label_set_long_mode(fn, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(fn, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(fn, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(fn, T_SUB, 0);
    lv_obj_align(fn, LV_ALIGN_TOP_MID, 0, 48);

    upBar = lv_bar_create(card);
    lv_obj_set_size(upBar, 124, 5);
    lv_obj_align(upBar, LV_ALIGN_TOP_MID, 0, 66);
    lv_bar_set_range(upBar, 0, 100);
    lv_obj_set_style_bg_color(upBar, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(upBar, T_ACCENT, LV_PART_INDICATOR);

    upPct = lv_label_create(card);
    lv_label_set_text(upPct, "0%");
    lv_obj_set_style_text_font(upPct, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(upPct, T_ACCENT, 0);
    lv_obj_align(upPct, LV_ALIGN_TOP_MID, 0, 76);

    upBytes = lv_label_create(card);
    char tb[32];
    snprintf(tb, sizeof(tb), "0.0 / %.1f MB", total / 1048576.0f);
    lv_label_set_text(upBytes, tb);
    lv_obj_set_style_text_font(upBytes, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(upBytes, T_SUB, 0);
    lv_obj_align(upBytes, LV_ALIGN_TOP_MID, 0, 94);

    lv_refr_now(nullptr);
}

static void upOnProgress(uint32_t got, uint32_t total, uint32_t bps) {
    if (!upLayer || !upBar || !total) return;
    int pct = (int)((uint64_t)got * 100 / total);
    lv_bar_set_value(upBar, pct, LV_ANIM_OFF);
    if (bps > 0 && got < total) {
        uint32_t eta = (total - got) / bps;
        lv_label_set_text_fmt(upPct, "%d%%   %u:%02u left", pct, (unsigned)(eta / 60), (unsigned)(eta % 60));
    } else {
        lv_label_set_text_fmt(upPct, "%d%%", pct);
    }
    char tb[40];   // libc snprintf: LVGL's formatter has no %f
    snprintf(tb, sizeof(tb), "%.1f / %.1f MB  %u KB/s",
             got / 1048576.0f, total / 1048576.0f, (unsigned)(bps / 1024));
    lv_label_set_text(upBytes, tb);
    upLastPct = pct;
    noteActivity();
    lv_timer_handler();
}

// Add (or refresh) one entry instead of rescanning the whole card: a full
// rescan probes every clip and stalled the next "put" in a batch upload.
static void libraryAddFile(const String &name, uint32_t size) {
    int slot = -1;
    for (int i = 0; i < fileCount; i++) if (files[i].name == name) { slot = i; break; }
    if (slot < 0) {
        if (fileCount >= MAX_FILES) return;
        slot = fileCount++;
    }
    Entry &e = files[slot];
    e.name = name;
    e.size = size;
    e.meta = AviMeta();
    File f = SD.open(("/" + name).c_str(), FILE_READ);
    if (f) {
        e.mtime = (uint32_t)f.getLastWrite();
        AviThumb::probe(f, e.meta);
        f.close();
    }
    AviThumb::removeCache(name.c_str());    // a replaced file needs a new thumb
    sortEntries();
}

static void upOnDone(bool ok, const char *msg, const String &name, uint32_t size) {
    gWatchdogArmed = true;
    if (ok) {
        libraryAddFile(name, size);
        sdFreeB = sdFreeB > size ? sdFreeB - size : 0;
        upLibDirty = true;
    }
    if (!upLayer) return;
    if (upSpin) lv_obj_add_flag(upSpin, LV_OBJ_FLAG_HIDDEN);
    if (upTitle) {
        lv_label_set_text(upTitle, ok ? "Saved to card" : "Upload failed");
        lv_obj_set_style_text_color(upTitle, ok ? lv_color_hex(0x34D399) : T_DANGER, 0);
    }
    if (upBar) {
        lv_bar_set_value(upBar, ok ? 100 : (upLastPct < 0 ? 0 : upLastPct), LV_ANIM_OFF);
        if (!ok) lv_obj_set_style_bg_color(upBar, T_DANGER, LV_PART_INDICATOR);
    }
    if (upPct) lv_label_set_text(upPct, ok ? "100%" : "!");
    if (upBytes) lv_label_set_text(upBytes, ok ? name.c_str() : (msg ? msg : "Try again"));
    lv_refr_now(nullptr);
    upHideAt = millis() + (ok ? 900 : 1800);
}

static void beginUpload(uint32_t size, uint32_t crc, String name) {
    if (!sdReady) { Serial.println("ERR nocard"); return; }
    if (g_mode == M_PLAYER) exitPlayer();      // the browser asked: stop and receive
    uplink.start(size, crc, name, sdFreeB);
}

// ---------------------------------------------------------------------
//  SD hot-plug: no card-detect pin on the module, so the slot is probed.
//  Mounted: a raw sector read every 1.5 s (two misses = removed).
//  Empty:   a quiet single-rate mount attempt every 1.2 s.
//  Never while a video plays or an upload writes (they report I/O errors
//  themselves).
// ---------------------------------------------------------------------
static uint32_t sdNextPoll = 0;
static uint8_t  sdMiss = 0;

static void cardWatch() {
    if (g_mode == M_PLAYER || g_mode == M_SPLASH || uplink.active() || upLayer) return;
    uint32_t now = millis();
    if ((int32_t)(now - sdNextPoll) < 0) return;

    if (sdReady) {
        sdNextPoll = now + 1500;
        if (sdCardResponds()) { sdMiss = 0; return; }
        if (++sdMiss < 2) { sdNextPoll = now + 200; return; }
        sdMiss = 0;
        onCardLost();
    } else {
        sdNextPoll = now + 1200;
        if (mountSD(true)) {
            sdMiss = 0;
            Serial.println("sd: card inserted");
            onCardMounted();
        }
    }
}

// ---------------------------------------------------------------------
//  serial protocol (full parity with S3 build + mini diagnostics)
// ---------------------------------------------------------------------
static String g_serLine;

static void handleCommand(const String &cmd) {
    if (uplink.handleCommand(cmd)) return;      // baud / ping
    uint32_t cardMB = (sdReady && SD.cardSize()) ? (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL)) : 0;

    if (cmd == "info") {
        Serial.printf("INFO %s %u %s %u mini %s\n",
                      ESP.getChipModel(),
                      (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                      APP_VERSION,
                      (unsigned)cardMB,
                      g_encoder ? "encoder" : "buttons");
    } else if (cmd == "ls") {
        uint32_t freeMB = (uint32_t)(sdFreeB / (1024ULL * 1024ULL));
        Serial.printf("LS %d %u %u\n", fileCount, (unsigned)cardMB, (unsigned)freeMB);
        for (int i = 0; i < fileCount; i++)
            Serial.printf("F\t%d\t%u\t%s\n", i, (unsigned)files[i].size, files[i].name.c_str());
        Serial.println("END");
    } else if (cmd == "refresh") {
        if (sdReady) { scanLibrary(); refreshSdSpace(); }
        if (g_mode == M_LIBRARY || g_mode == M_NOCARD) buildLibrary();
        Serial.println("OK refresh");
    } else if (cmd.startsWith("rm ")) {
        int i = cmd.substring(3).toInt();
        // never delete the file the decoder still has open
        if (g_mode == M_PLAYER && i == currentIndex) exitPlayer();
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
        if (g_mode == M_PLAYER) exitPlayer();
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
        if (k == "play") g_injectedEv = EV_PLAY;
        else if (k == "up") g_injectedEv = EV_UP;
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
        Serial.printf("cfg: bright=%u vol=%u boost=%d loop=%d shuf=%d rprompt=%d hide=%us sleep=%d/%um sort=%s rot=%u\n",
                      (unsigned)brightness, (unsigned)volume, (int)boostOn, (int)loopMode,
                      (int)shuffleOn, (int)resumePromptOn, (unsigned)hideSec,
                      (int)sleepOn, (unsigned)sleepMin, sortName(), (unsigned)screenRotation());
        Serial.printf("sd: %s %u kHz ioerr=%d heap=%u maxblk=%u encEdges=%lu\n",
                      sdReady ? "mounted" : "none",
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
    tft.setRotation(screenRotation());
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
    // Empty the 128-byte UART FIFO after 16 bytes instead of ~120: at 2 Mbaud
    // the default leaves ~40 us of slack and bytes were lost mid-upload.
    Serial.setRxFIFOFull(16);
    delay(150);
    Serial.printf("\n=== %s %s (mini 1.8 ST7735, %s) ===\n", APP_NAME, APP_VERSION, g_encoder ? "encoder" : "buttons");

    xTaskCreatePinnedToCore(hangWatchdog, "wdog", 2560, nullptr, 1, nullptr, 1);

    player.attachAudio(&audio);
    // 4 KB card blocks; 12 KB window stays well under the 16 KB RX buffer.
    uplink.configure(4096, 12 * 1024, upOnOpen, upOnProgress, upOnDone);
    loadSettings();
    audio.setBoost(boostOn);
    audio.setVolume(volume);
    lastActivity = millis();

    initDisplay();
    inputInit();
    initLvgl();

    lv_obj_t *bar = showSplash();

    if (!mountSD()) {
        Serial.println("SD mount failed - waiting for a card (hot-plug)");
        buildNoCard();
        sdNextPoll = millis() + 1200;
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

    if (uplink.active()) uplink.service();
    else pollSerial();
    uplink.tick();

    if (upHideAt && (int32_t)(millis() - upHideAt) >= 0 && !uplink.active()) {
        upHideAt = 0;
        uploadUiClose();
        if (upLibDirty && g_mode == M_LIBRARY) buildLibrary();
        upLibDirty = false;
    }

    idleCheck();

    if (pendingCardRecover && g_mode != M_PLAYER && !uplink.active()) {
        pendingCardRecover = false;
        recoverCard();              // shows the library, or the hot-plug wait screen
    }
    cardWatch();

    if (g_mode == M_PLAYER) {
        playerLoop();
        return;
    }

    gLoopPhase = 6;
    lv_timer_handler();

    Ev e = readEvent();
    if (e != EV_NONE) {
        if (g_mode == M_LIBRARY) {
            if (e == EV_UP || e == EV_DOWN) {
                // every detent that queued during the last redraw counts
                int ns = g_sel + ((e == EV_DOWN) ? 1 : -1) + drainDetents();
                if (ns < 0) ns = 0;
                if (ns > fileCount - 1) ns = fileCount - 1;
                if (ns < 0) ns = 0;
                if (ns != g_sel) { g_sel = ns; buildLibrary(); }
            }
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
        } else if (g_mode == M_NOCARD) {
            if (e == EV_SELECT || e == EV_PLAY) sdNextPoll = 0;          // probe right now
            else if (e == EV_BACK) { g_menuSel = 0; buildMenu(); }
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
