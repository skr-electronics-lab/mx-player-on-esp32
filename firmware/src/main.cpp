// =====================================================================
//  MX Player on ESP32 - MJPEG video player for ESP32-S3
//
//  320x240 ILI9341 + XPT2046 + MAX98357A + microSD.
//  Library and settings are LVGL; the player draws straight to the panel
//  so a frame push never fights the widgets.
// =====================================================================

#include <Arduino.h>
#include <lvgl.h>
#include <TFT_eSPI.h>
#include <SPI.h>
#include <XPT2046_Touchscreen.h>
#include <SD.h>
#include <Preferences.h>
#include <math.h>
#include <esp_heap_caps.h>

#include "app_config.h"
#include "theme.h"
#include "AviPlayer.h"
#include "AudioOut.h"
#include "AviThumb.h"
#include "Uplink.h"

// ---------------------------------------------------------------------
//  hardware
// ---------------------------------------------------------------------
static TFT_eSPI tft = TFT_eSPI();
static SPIClass touchSPI(HSPI);
static XPT2046_Touchscreen ts(PIN_TOUCH_CS);

static AudioOut  audio;
static AviPlayer player(&tft);
static Uplink    uplink;
static uint32_t  sdNextPoll = 0;     // next SD hot-plug probe
static void uploadUiOpen(const String &name, uint32_t total);
static void uploadUiUpdate(uint32_t got, uint32_t total, uint32_t bps);
static void uploadUiDone(bool ok, const char *msg, const String &name, uint32_t size);
static Preferences prefs;

// ---------------------------------------------------------------------
//  hang watchdog
//
//  A flaky card used to leave the main loop spinning inside the SD driver:
//  the frame froze and touch never answered again. The player now bounds
//  every read, and this task is the last line of defence - if the loop has
//  not moved for 8 s, log the stage it was in and restart.
// ---------------------------------------------------------------------
volatile uint32_t gLoopBeat  = 0;
volatile uint8_t  gLoopPhase = 0;   // 1 idle, 2 tick, 3 touch, 4 draw, 5 open, 6 lvgl, 7 serial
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
//  persisted settings
// ---------------------------------------------------------------------
static uint8_t brightness = 220;   // 0..255 PWM
static uint8_t volume     = 75;    // 0..100
static bool    loopMode   = false;
static bool    shuffleOn  = false;
static bool    boostOn    = false;
static bool    resumePromptOn = true;   // ask to continue where you stopped
static uint8_t hideSec    = 10;    // controls auto-hide
static uint8_t zoomIdx    = 0;     // FIT / FILL / 1.5x

static void setZoomIdx(uint8_t idx);
static void zoomPctLabel(char *out, size_t n);

// ---------------------------------------------------------------------
//  library
// ---------------------------------------------------------------------
struct Entry {
    String    name;
    uint32_t  size;
    uint32_t  mtime;
    AviMeta   meta;
    uint16_t *thumb;
    lv_img_dsc_t dsc;
};

static Entry files[MAX_FILES];
static int   fileCount = 0;
static int   currentIndex = -1;

static uint8_t  sortMode = 0;      // 0 name, 1 size, 2 date
static uint8_t  sleepMin = 2;      // 1 / 2 / 5 / 10 minutes
static bool     sleepOn  = true;
static uint32_t lastActivity = 0;
static bool     screenAsleep = false;

// ---------------------------------------------------------------------
//  LVGL objects
// ---------------------------------------------------------------------
static lv_obj_t *scrSplash, *scrLibrary, *scrSettings, *scrMessage;
static lv_obj_t *listBox, *countLabel, *freeLabel, *msgLabel, *msgSub, *msgHint;
static bool      msgNoCard = false;   // message screen is the hot-plug wait
static lv_obj_t *brightSlider, *volSlider, *brightVal, *volVal;
static lv_obj_t *loopSw, *shuffleSw, *boostSw, *resumeSw;
static lv_obj_t *tabBtns[4], *tabLabels[4], *settingsPages[4];
static int       settingsTab = 0;
static lv_obj_t *splashBar;

// ---------------------------------------------------------------------
//  player state
// ---------------------------------------------------------------------
static bool     inPlayer = false;
static bool     overlay = false;
static uint32_t overlayAt = 0;
static bool     locked = false;          // controls locked, taps ignored
static bool     lockCardShown = false;
static bool     pendingCardRecover = false;  // shown "card error", retry from loop()
static uint32_t sdMountedHz = 0;             // speed the card actually mounted at
static bool     sdReady = false;             // a card is mounted right now
static uint32_t sdCapHz = SD_SPI_HZ;         // learned SD speed cap (NVS "sdhz")
static uint64_t sdTotalB = 0, sdFreeB = 0;   // cached: f_getfree can be slow
static bool     resumeAfter = true;   // the decoder should run when chrome hides


static uint32_t ignoreTouchUntil = 0;
static bool     touchResetRequest = false;

// ---------------------------------------------------------------------
//  settings persistence
// ---------------------------------------------------------------------
static void loadSettings() {
    prefs.begin(NVS_NS, true);
    brightness = prefs.getUChar("bright", 220);
    volume     = prefs.getUChar("vol", 75);
    loopMode   = prefs.getBool("loop", false);
    shuffleOn  = prefs.getBool("shuf", false);
    boostOn    = prefs.getBool("boost", false);
    resumePromptOn = prefs.getBool("rprompt", true);
    hideSec    = prefs.getUChar("hide", 10);
    sleepMin   = prefs.getUChar("sleep", 2);
    sleepOn    = prefs.getBool("son", true);
    sortMode   = prefs.getUChar("sort", 0);
    sdCapHz    = prefs.getUInt("sdhz", SD_SPI_HZ);
    prefs.end();
    if (sdCapHz > SD_SPI_HZ || sdCapHz < SD_SPI_HZ_MIN) sdCapHz = SD_SPI_HZ;
    if (hideSec != 5 && hideSec != 10 && hideSec != 20) hideSec = 10;
    if (sleepMin != 1 && sleepMin != 2 && sleepMin != 5 && sleepMin != 10) sleepMin = 2;
    if (sortMode > 2) sortMode = 0;
    if (volume > 100) volume = 100;
    if (brightness < 20) brightness = 20;
}

static void saveSetting(const char *key, uint8_t v) {
    prefs.begin(NVS_NS, false);
    prefs.putUChar(key, v);
    prefs.end();
}

static void saveFlag(const char *key, bool v) {
    prefs.begin(NVS_NS, false);
    prefs.putBool(key, v);
    prefs.end();
}

static void applyBrightness() {
    ledcWrite(0, screenAsleep ? 0 : brightness);
}

// ---------------------------------------------------------------------
//  idle screen off
//
//  Only sleeps when nothing is being watched: the library, settings, or a
//  paused player. Any touch or the BOOT button wakes it, and that first
//  touch is consumed so it does not also press something.
// ---------------------------------------------------------------------
static void noteActivity() {
    lastActivity = millis();
}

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

static void idleCheck() {
    if (!sleepOn || !sleepMin || screenAsleep) return;

    // watching a video: never blank the screen
    if (inPlayer && player.playing() && !overlay) {
        lastActivity = millis();
        return;
    }

    if (millis() - lastActivity > (uint32_t)sleepMin * 60000UL) screenSleepNow();
}

// ---------------------------------------------------------------------
//  touch - debounced
//
//  The XPT2046 shares the HSPI bus with the panel and the card. A read
//  taken while the bus is busy can return a plausible but wrong point,
//  and a single bad read used to pause the video. Two agreeing samples
//  plus a rail check are enough to reject that.
// ---------------------------------------------------------------------
static bool touchRaw(int &x, int &y) {
    if (!ts.touched()) return false;
    TS_Point p = ts.getPoint();

    // open circuit / rail reads are noise, never a finger
    if (p.x <= 12 || p.x >= 4083 || p.y <= 12 || p.y >= 4083) return false;

    x = constrain(map(p.x, TOUCH_RAW_X_MIN, TOUCH_RAW_X_MAX, SCR_W - 1, 0), 0, SCR_W - 1);
    y = constrain(map(p.y, TOUCH_RAW_Y_MIN, TOUCH_RAW_Y_MAX, SCR_H - 1, 0), 0, SCR_H - 1);

    // the panel edge is where contact reads worst; nothing lives there
    if (x <= 2 || x >= SCR_W - 3 || y <= 2 || y >= SCR_H - 3) return false;
    return true;
}

static uint32_t touchPolls = 0, touchMaxGap = 0;

static bool readTouch(int &x, int &y) {
    static int      cx = 0, cy = 0;
    static bool     down = false;
    static bool     haveFirst = false;
    static uint32_t firstMs = 0, lastGoodMs = 0, lastPollMs = 0;

    x = cx;
    y = cy;

    uint32_t now = millis();
    if (now < 1500) { down = false; haveFirst = false; return false; }
    if ((int32_t)(now - ignoreTouchUntil) < 0) { down = false; haveFirst = false; return false; }
    if (player.isPushing() && player.isOpen()) return down;

    if (touchResetRequest) {
        touchResetRequest = false;
        down = false;
        haveFirst = false;
        lastGoodMs = now;
        lastPollMs = now;
    }

    uint32_t gap = now - lastPollMs;
    if (gap > touchMaxGap) touchMaxGap = gap;
    touchPolls++;

    if (gap < 8) return down;                 // do not hammer the shared bus
    lastPollMs = now;

    int nx, ny;
    if (!touchRaw(nx, ny)) {
        // release: two misses, or 40 ms with no contact. A single bad read
        // from the shared SPI bus must not look like a finger lift.
        if (down && (now - lastGoodMs) < 40) return true;
        down = false;
        haveFirst = false;
        return false;
    }

    lastGoodMs = now;
    noteActivity();

    // first contact while the screen is off only wakes it
    if (screenAsleep) {
        screenWake();
        down = false;
        haveFirst = false;
        return false;
    }

    if (!down) {
        // Acquire on TIME, not on a sample count: during video playback this
        // is polled once per frame, so counting samples made taps invisible.
        if (!haveFirst || abs(nx - cx) > 8 || abs(ny - cy) > 8) {
            cx = nx;
            cy = ny;
            firstMs = now;
            haveFirst = true;
            return false;
        }
        if (now - firstMs >= 20) down = true;
        else { x = cx; y = cy; return false; }
    }

    // once down, always follow the latest point
    cx = nx;
    cy = ny;
    x = cx;
    y = cy;
    return true;
}

// ---------------------------------------------------------------------
//  LVGL plumbing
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

static void touchRead(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    int x, y;
    if (!readTouch(x, y)) { data->state = LV_INDEV_STATE_REL; return; }
    data->state = LV_INDEV_STATE_PR;
    data->point.x = x;
    data->point.y = y;
}

static lv_obj_t *label(lv_obj_t *parent, const char *txt, lv_color_t col, const lv_font_t *font) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, col, 0);
    if (font) lv_obj_set_style_text_font(l, font, 0);
    return l;
}

static lv_obj_t *iconButton(lv_obj_t *parent, const char *sym, int x, int y, int w, int h, lv_event_cb_t cb) {
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_bg_color(b, T_SURFACE2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, T_LINE, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_bg_color(b, T_LINE, LV_STATE_PRESSED);
    lv_obj_t *l = label(b, sym, T_TEXT, &lv_font_montserrat_16);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

// small dot used as a separator in metadata rows
static lv_obj_t *dot(lv_obj_t *parent) {
    lv_obj_t *d = lv_obj_create(parent);
    lv_obj_set_size(d, 3, 3);
    lv_obj_set_style_bg_color(d, T_SUB, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(d, 0, 0);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE);
    return d;
}

// ---------------------------------------------------------------------
//  file scan
// ---------------------------------------------------------------------
static bool hasAviSuffix(const String &n) {
    if (n.length() < 4) return false;
    String t = n.substring(n.length() - 4);
    t.toLowerCase();
    return t == ".avi";
}

// ---- sorting ---------------------------------------------------------
static bool entryBefore(const Entry &a, const Entry &b) {
    if (sortMode == 1) return a.size > b.size;      // biggest first
    if (sortMode == 2) return a.mtime > b.mtime;    // newest first
    return a.name.compareTo(b.name) < 0;            // A-Z
}

static void sortEntries() {
    for (int i = 0; i < fileCount - 1; i++)
        for (int j = i + 1; j < fileCount; j++)
            if (entryBefore(files[j], files[i])) {
                Entry t = files[i];
                files[i] = files[j];
                files[j] = t;
            }
}

static void scanLibrary() {
    fileCount = 0;
    for (int i = 0; i < MAX_FILES; i++) {
        // free the old thumbnail: a rescan after every upload used to leak
        // ~9.6 KB of PSRAM per clip until allocations started failing
        if (files[i].thumb) { free(files[i].thumb); files[i].thumb = nullptr; }
        files[i].name = "";
        files[i].size = 0;
        files[i].mtime = 0;
        files[i].thumb = nullptr;
        memset(&files[i].dsc, 0, sizeof(lv_img_dsc_t));
    }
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

// Decode (or load) one thumbnail per clip. Cached on the card so this
// only costs real time the first time a file is seen.
static void buildThumbs() {
    for (int i = 0; i < fileCount; i++) {
        if (files[i].thumb) continue;
        uint16_t *buf = (uint16_t *)heap_caps_malloc((size_t)THUMB_W * THUMB_H * 2, MALLOC_CAP_SPIRAM);
        if (!buf) buf = (uint16_t *)malloc((size_t)THUMB_W * THUMB_H * 2);
        if (!buf) continue;

        bool fromCache = files[i].meta.ok &&
                         AviThumb::loadCache(files[i].name.c_str(), files[i].meta, buf, THUMB_W, THUMB_H);
        bool ok = fromCache;

        if (!ok && files[i].meta.ok) {
            String path = "/" + files[i].name;
            File f = SD.open(path.c_str(), FILE_READ);
            if (f) {
                ok = AviThumb::render(f, files[i].meta, buf, THUMB_W, THUMB_H);
                f.close();
            }
            if (ok) AviThumb::saveCache(files[i].name.c_str(), files[i].meta, buf, THUMB_W, THUMB_H);
        }

        if (!ok) { free(buf); continue; }

        files[i].thumb = buf;
        lv_img_dsc_t *d = &files[i].dsc;
        d->header.always_zero = 0;
        d->header.reserved = 0;
        d->header.cf = LV_IMG_CF_TRUE_COLOR;
        d->header.w = THUMB_W;
        d->header.h = THUMB_H;
        d->data_size = (uint32_t)THUMB_W * THUMB_H * 2;
        d->data = (const uint8_t *)buf;

        if (splashBar) {
            lv_bar_set_value(splashBar, 40 + (60 * (i + 1)) / fileCount, LV_ANIM_OFF);
            lv_timer_handler();
        }
        Serial.printf("thumb: %s  %s\n", files[i].name.c_str(),
                      fromCache ? "cache" : (ok ? "decoded" : "failed"));
    }
}

static void humanSize(char *out, size_t n, uint32_t bytes) {
    if (bytes >= 1024UL * 1024UL)
        snprintf(out, n, "%.1f MB", bytes / (1024.0f * 1024.0f));
    else
        snprintf(out, n, "%u KB", (unsigned)(bytes / 1024));
}

static void humanTime(char *out, size_t n, uint32_t sec) {
    if (sec >= 3600) snprintf(out, n, "%u:%02u:%02u", sec / 3600, (sec / 60) % 60, sec % 60);
    else             snprintf(out, n, "%u:%02u", sec / 60, sec % 60);
}

// ---------------------------------------------------------------------
//  library screen
// ---------------------------------------------------------------------
static void openSettingsCb(lv_event_t *e);
static void startVideo(int idx, float startAt = 0.0f);
static void requestPlay(int idx);
static void savePosition();
static void closeResumeDlg();
static void exitPlayer();
static void refreshLibrary();
static void sortCb(lv_event_t *e);

static lv_obj_t *sortLbl;

static void updateSortLabel() {
    static const char *T[3] = {"A-Z", "SIZE", "DATE"};
    if (sortLbl) lv_label_set_text(sortLbl, T[sortMode]);
}
static void rowLongCb(lv_event_t *e);

// A long press fires LV_EVENT_LONG_PRESSED, and the finger release still
// delivers LV_EVENT_CLICKED to the same row - which used to start the video
// right after the delete dialog appeared. dlgOpen swallows that click, and
// swallowUntil covers the case where the dialog closes in between.
static lv_obj_t *dlgLayer = nullptr;
static uint32_t  swallowClickUntil = 0;

static int rowIndexOf(lv_event_t *e) {
    // Walk up from whatever was clicked until an object carrying the row
    // index is found. This works whether the tap lands on the row, the
    // thumbnail or a label.
    lv_obj_t *o = lv_event_get_current_target(e);
    while (o) {
        void *ud = lv_obj_get_user_data(o);
        if (ud) return (int)(intptr_t)ud - 1;
        o = lv_obj_get_parent(o);
    }
    return -1;
}

static void rowClickedCb(lv_event_t *e) {
    if (dlgLayer) return;                                  // dialog is up
    if ((int32_t)(millis() - swallowClickUntil) < 0) return;
    int idx = rowIndexOf(e);
    Serial.printf("row click: %d\n", idx);
    requestPlay(idx);
}

static void buildLibrary() {
    scrLibrary = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scrLibrary, T_BG, 0);
    lv_obj_set_style_bg_opa(scrLibrary, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scrLibrary, 0, 0);
    lv_obj_clear_flag(scrLibrary, LV_OBJ_FLAG_SCROLLABLE);

    // ---- header ----
    lv_obj_t *head = lv_obj_create(scrLibrary);
    lv_obj_set_size(head, SCR_W, HEAD_H);
    lv_obj_set_pos(head, 0, 0);
    lv_obj_set_style_bg_color(head, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(head, 1, 0);
    lv_obj_set_style_border_side(head, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(head, T_LINE, 0);
    lv_obj_set_style_radius(head, 0, 0);
    lv_obj_set_style_pad_all(head, 0, 0);
    lv_obj_clear_flag(head, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t1 = label(head, APP_NAME, T_TEXT, &lv_font_montserrat_20);
    lv_obj_set_pos(t1, 16, 3);

    // count | dot | free space - flex so nothing can overlap
    lv_obj_t *meta = lv_obj_create(head);
    lv_obj_set_size(meta, 186, 16);
    lv_obj_set_pos(meta, 12, 29);
    lv_obj_set_style_bg_opa(meta, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(meta, 0, 0);
    lv_obj_set_style_pad_all(meta, 0, 0);
    lv_obj_set_style_pad_column(meta, 8, 0);
    lv_obj_set_layout(meta, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(meta, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(meta, LV_OBJ_FLAG_CLICKABLE);

    countLabel = label(meta, "0 videos", T_SUB, &lv_font_montserrat_12);
    dot(meta);
    freeLabel = label(meta, "", T_SUB, &lv_font_montserrat_12);

    // sort chip: name / size / date
    lv_obj_t *sb = lv_obj_create(head);
    lv_obj_set_size(sb, 60, 26);
    lv_obj_set_pos(sb, SCR_W - 116, 8);
    lv_obj_set_style_bg_color(sb, T_SURFACE2, 0);
    lv_obj_set_style_bg_opa(sb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(sb, T_LINE, 0);
    lv_obj_set_style_border_width(sb, 1, 0);
    lv_obj_set_style_radius(sb, 8, 0);
    lv_obj_set_style_pad_all(sb, 0, 0);
    lv_obj_set_style_bg_color(sb, T_LINE, LV_STATE_PRESSED);
    lv_obj_add_flag(sb, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(sb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(sb, sortCb, LV_EVENT_CLICKED, NULL);
    sortLbl = label(sb, "A-Z", T_SUB, &lv_font_montserrat_12);
    lv_obj_center(sortLbl);
    updateSortLabel();

    iconButton(head, LV_SYMBOL_SETTINGS, SCR_W - 48, 8, 36, 30, openSettingsCb);

    // ---- list ----
    listBox = lv_obj_create(scrLibrary);
    lv_obj_set_size(listBox, SCR_W, SCR_H - HEAD_H);
    lv_obj_set_pos(listBox, 0, HEAD_H);
    lv_obj_set_style_bg_opa(listBox, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(listBox, 0, 0);
    lv_obj_set_style_radius(listBox, 0, 0);
    lv_obj_set_style_pad_all(listBox, 8, 0);
    lv_obj_set_style_pad_row(listBox, 10, 0);
    lv_obj_set_layout(listBox, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(listBox, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(listBox, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(listBox, LV_SCROLLBAR_MODE_OFF);
}

static void refreshLibrary() {
    lv_obj_clean(listBox);

    char buf[48];
    snprintf(buf, sizeof(buf), "%d video%s", fileCount, fileCount == 1 ? "" : "s");
    lv_label_set_text(countLabel, buf);

    char gb[40];
    if (sdReady) snprintf(gb, sizeof(gb), "%.1f GB free", sdFreeB / (1024.0 * 1024.0 * 1024.0));
    else snprintf(gb, sizeof(gb), "no card");
    lv_label_set_text(freeLabel, gb);

    if (fileCount == 0) {
        lv_obj_t *box = lv_obj_create(listBox);
        lv_obj_set_size(box, lv_pct(100), 140);
        lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(box, 0, 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *ic = label(box, LV_SYMBOL_VIDEO, T_LINE, &lv_font_montserrat_28);
        lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 18);
        lv_obj_t *a = label(box, "No videos on the card", T_TEXT, &lv_font_montserrat_14);
        lv_obj_align(a, LV_ALIGN_TOP_MID, 0, 62);
        lv_obj_t *b = label(box, "Copy .avi files to the card root", T_SUB, &lv_font_montserrat_12);
        lv_obj_align(b, LV_ALIGN_TOP_MID, 0, 84);
        return;
    }

    for (int i = 0; i < fileCount; i++) {
        lv_obj_t *row = lv_obj_create(listBox);
        lv_obj_set_size(row, lv_pct(100), ROW_H);
        lv_obj_set_style_bg_color(row, T_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, T_SURFACE2, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, T_LINE, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        // The index lives on the row object, not in the event user data:
        // a click that lands on a child (thumbnail, label) bubbles up, and
        // reading the target object is reliable in every case.
        lv_obj_set_user_data(row, (void *)(intptr_t)(i + 1));
        lv_obj_add_event_cb(row, rowClickedCb, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(row, rowLongCb, LV_EVENT_LONG_PRESSED, NULL);

        // thumbnail well
        lv_obj_t *well = lv_obj_create(row);
        lv_obj_set_size(well, 88, THUMB_H);
        lv_obj_set_pos(well, 8, 8);
        lv_obj_set_style_bg_color(well, lv_color_hex(0x101010), 0);
        lv_obj_set_style_bg_opa(well, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(well, 0, 0);
        lv_obj_set_style_radius(well, 6, 0);
        lv_obj_set_style_pad_all(well, 0, 0);
        lv_obj_clear_flag(well, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(well, LV_OBJ_FLAG_CLICKABLE);

        if (files[i].thumb) {
            lv_obj_t *img = lv_img_create(well);
            lv_img_set_src(img, &files[i].dsc);
            lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
            lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_t *ph = label(well, LV_SYMBOL_VIDEO, T_LINE, &lv_font_montserrat_20);
            lv_obj_center(ph);
        }

        // title - one line, scrolls only when it does not fit
        lv_obj_t *name = label(row, files[i].name.c_str(), T_TEXT, &lv_font_montserrat_14);
        lv_obj_set_pos(name, 104, 16);
        lv_obj_set_size(name, 176, 20);
        lv_label_set_long_mode(name, LV_LABEL_LONG_SCROLL_CIRCULAR);

        // metadata - flex row, so size / time / resolution can never collide
        lv_obj_t *meta = lv_obj_create(row);
        lv_obj_set_size(meta, 180, 16);
        lv_obj_set_pos(meta, 104, 42);
        lv_obj_set_style_bg_opa(meta, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(meta, 0, 0);
        lv_obj_set_style_pad_all(meta, 0, 0);
        lv_obj_set_style_pad_column(meta, 6, 0);
        lv_obj_set_layout(meta, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_clear_flag(meta, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(meta, LV_OBJ_FLAG_CLICKABLE);

        char sz[16];
        humanSize(sz, sizeof(sz), files[i].size);
        label(meta, sz, T_SUB, &lv_font_montserrat_12);

        if (files[i].meta.durSec > 0) {
            dot(meta);
            char tm[16];
            humanTime(tm, sizeof(tm), files[i].meta.durSec);
            label(meta, tm, T_SUB, &lv_font_montserrat_12);
        }

        if (files[i].meta.width > 0) {
            dot(meta);
            char rs[20];
            snprintf(rs, sizeof(rs), "%ux%u", files[i].meta.width, files[i].meta.height);
            label(meta, rs, T_SUB, &lv_font_montserrat_12);
        }

        lv_obj_t *chev = label(row, LV_SYMBOL_RIGHT, T_SUB, &lv_font_montserrat_16);
        lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -10, 0);
    }
}

// ---------------------------------------------------------------------
//  settings - four pages, no scrolling
// ---------------------------------------------------------------------
static void showNoCard();
static bool sdReadyNow();

static void backToLibraryCb(lv_event_t *e) {
    if (!sdReadyNow()) { showNoCard(); return; }
    lv_scr_load(scrLibrary);
}

// cycle the library order: name -> size -> date
static void sortCb(lv_event_t *e) {
    sortMode = (uint8_t)((sortMode + 1) % 3);
    saveSetting("sort", sortMode);
    sortEntries();
    updateSortLabel();
    refreshLibrary();
    Serial.printf("sort: %u\n", sortMode);
}

static void updateBrightLabel() {
    char b[16];
    snprintf(b, sizeof(b), "%d%%", (brightness * 100) / 255);
    lv_label_set_text(brightVal, b);
}

static void updateVolLabel() {
    char b[16];
    snprintf(b, sizeof(b), "%d%%", volume);
    lv_label_set_text(volVal, b);
}

static void brightChangedCb(lv_event_t *e) {
    brightness = (uint8_t)lv_slider_get_value(lv_event_get_target(e));
    applyBrightness();
    updateBrightLabel();
}

static void volChangedCb(lv_event_t *e) {
    volume = (uint8_t)lv_slider_get_value(lv_event_get_target(e));
    audio.setVolume(volume);
    updateVolLabel();
}

static void loopChangedCb(lv_event_t *e) {
    loopMode = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    player.setLoop(loopMode);
    saveFlag("loop", loopMode);
}

static void shuffleChangedCb(lv_event_t *e) {
    shuffleOn = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    saveFlag("shuf", shuffleOn);
}

static void boostChangedCb(lv_event_t *e) {
    boostOn = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    audio.setBoost(boostOn);
    saveFlag("boost", boostOn);
}

static void resumeChangedCb(lv_event_t *e) {
    resumePromptOn = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    saveFlag("rprompt", resumePromptOn);
}

// ---- hide-controls choice -------------------------------------------
// Three plain buttons instead of a button matrix: the matrix draws its
// rounded items with a light edge on this panel, which showed as white
// corners.
static lv_obj_t *hideBtns[3];

static void styleChoice(lv_obj_t *b, bool on) {
    lv_obj_set_style_bg_color(b, on ? T_ACCENT : T_SURFACE2, 0);
    lv_obj_set_style_border_color(b, on ? T_ACCENT : T_LINE, 0);
    lv_obj_t *l = lv_obj_get_child(b, 0);
    if (l) lv_obj_set_style_text_color(l, on ? lv_color_hex(0x061018) : T_TEXT, 0);
}

static void setHideChoice(int idx) {
    if (idx < 0 || idx > 2) idx = 1;
    hideSec = (idx == 0) ? 5 : (idx == 2) ? 20 : 10;
    saveSetting("hide", hideSec);
    for (int k = 0; k < 3; k++) styleChoice(hideBtns[k], k == idx);
}

static void hideChoiceCb(lv_event_t *e) {
    setHideChoice((int)(intptr_t)lv_event_get_user_data(e));
}

// ---- building blocks -------------------------------------------------
static lv_obj_t *settingsCard(lv_obj_t *parent, int h) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_width(c, lv_pct(100));
    lv_obj_set_height(c, h);
    lv_obj_set_style_bg_color(c, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, T_LINE, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static lv_obj_t *sliderCard(lv_obj_t *parent, const char *title, lv_color_t accent,
                            lv_obj_t **outVal, lv_obj_t **outSlider) {
    lv_obj_t *c = settingsCard(parent, 84);

    lv_obj_t *t = label(c, title, T_TEXT, &lv_font_montserrat_14);
    lv_obj_set_pos(t, 16, 10);

    lv_obj_t *v = label(c, "0%", accent, &lv_font_montserrat_14);
    lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -16, 10);
    *outVal = v;

    lv_obj_t *s = lv_slider_create(c);
    lv_obj_set_size(s, SCR_W - 20 - 32, 8);
    lv_obj_set_pos(s, 16, 46);
    lv_obj_set_style_bg_color(s, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, accent, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, T_TEXT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 4, LV_PART_KNOB);
    *outSlider = s;
    return c;
}

static lv_obj_t *switchCardH(lv_obj_t *parent, const char *sym, const char *title,
                             lv_obj_t **outSw, int h) {
    lv_obj_t *c = settingsCard(parent, h);

    lv_obj_t *ic = label(c, sym, T_ACCENT, &lv_font_montserrat_16);
    lv_obj_set_pos(ic, 16, h / 2 - 9);

    lv_obj_t *t = label(c, title, T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t, 48, h / 2 - 8);

    lv_obj_t *sw = lv_switch_create(c);
    lv_obj_set_size(sw, 44, 24);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_set_style_bg_color(sw, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, T_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, T_TEXT, LV_PART_KNOB);
    *outSw = sw;
    return c;
}

static lv_obj_t *switchCard(lv_obj_t *parent, const char *sym, const char *title, lv_obj_t **outSw) {
    return switchCardH(parent, sym, title, outSw, 44);
}

static lv_obj_t *infoLast = nullptr;    // text label of the last infoCard

static lv_obj_t *infoCard(lv_obj_t *parent, const char *sym, const char *text) {
    lv_obj_t *c = settingsCard(parent, 44);

    lv_obj_t *ic = label(c, sym, T_SUB, &lv_font_montserrat_16);
    lv_obj_set_pos(ic, 16, 13);

    lv_obj_t *t = label(c, text, T_SUB, &lv_font_montserrat_12);
    lv_obj_set_pos(t, 48, 15);
    infoLast = t;
    return c;
}

static lv_obj_t *storageLbl = nullptr;

static void updateStorageLabel() {
    if (!storageLbl) return;
    char st[64];
    if (sdReady)
        snprintf(st, sizeof(st), "%.1f GB free of %.1f GB",
                 sdFreeB / (1024.0 * 1024.0 * 1024.0), sdTotalB / (1024.0 * 1024.0 * 1024.0));
    else
        snprintf(st, sizeof(st), "No card inserted");
    lv_label_set_text(storageLbl, st);
}

static void buildHideRow(lv_obj_t *parent) {
    lv_obj_t *c = settingsCard(parent, 44);

    lv_obj_t *t = label(c, "Hide controls", T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t, 16, 15);

    static const char *TXT[3] = {"5 s", "10 s", "20 s"};
    int sel = (hideSec == 5) ? 0 : (hideSec == 20) ? 2 : 1;

    for (int k = 0; k < 3; k++) {
        lv_obj_t *b = lv_btn_create(c);
        lv_obj_set_size(b, 54, 26);
        lv_obj_set_pos(b, 114 + k * 58, 9);
        lv_obj_set_style_radius(b, 7, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, hideChoiceCb, LV_EVENT_CLICKED, (void *)(intptr_t)k);

        lv_obj_t *l = label(b, TXT[k], T_TEXT, &lv_font_montserrat_12);
        lv_obj_center(l);
        hideBtns[k] = b;
        styleChoice(b, k == sel);
    }
}

// ---- screen off after idle ------------------------------------------
static lv_obj_t *sleepBtns[4];
static lv_obj_t *sleepSw;

static void styleSleep(int sel) {
    for (int k = 0; k < 4; k++) {
        styleChoice(sleepBtns[k], sleepOn && k == sel);
        lv_obj_set_style_opa(sleepBtns[k], sleepOn ? LV_OPA_COVER : LV_OPA_40, 0);
    }
}

static int sleepSel() {
    return (sleepMin == 1) ? 0 : (sleepMin == 2) ? 1 : (sleepMin == 5) ? 2 : 3;
}

static void sleepChoiceCb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    sleepMin = (i == 0) ? 1 : (i == 1) ? 2 : (i == 2) ? 5 : 10;
    saveSetting("sleep", sleepMin);

    if (!sleepOn) {                 // picking a time turns the feature on
        sleepOn = true;
        saveFlag("son", sleepOn);
        if (sleepSw) lv_obj_add_state(sleepSw, LV_STATE_CHECKED);
    }
    styleSleep(i);
    lastActivity = millis();
    Serial.printf("sleep: %s %u min\n", sleepOn ? "on" : "off", sleepMin);
}

static void sleepSwitchCb(lv_event_t *e) {
    sleepOn = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    saveFlag("son", sleepOn);
    styleSleep(sleepSel());
    lastActivity = millis();
    Serial.printf("sleep: %s\n", sleepOn ? "on" : "off");
}

// ---- playback: loop + shuffle on one row ----------------------------
static void styleSwitch(lv_obj_t *sw) {
    lv_obj_set_style_bg_color(sw, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, T_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, T_TEXT, LV_PART_KNOB);
}

static void buildPlaybackRow(lv_obj_t *parent) {
    lv_obj_t *c = settingsCard(parent, 44);

    lv_obj_t *i1 = label(c, LV_SYMBOL_LOOP, T_ACCENT, &lv_font_montserrat_16);
    lv_obj_set_pos(i1, 16, 13);
    lv_obj_t *t1 = label(c, "Loop", T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t1, 42, 15);
    loopSw = lv_switch_create(c);
    lv_obj_set_size(loopSw, 40, 22);
    lv_obj_set_pos(loopSw, 84, 11);
    styleSwitch(loopSw);
    lv_obj_add_event_cb(loopSw, loopChangedCb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *i2 = label(c, LV_SYMBOL_SHUFFLE, T_ACCENT, &lv_font_montserrat_16);
    lv_obj_set_pos(i2, 150, 13);
    lv_obj_t *t2 = label(c, "Shuffle", T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t2, 176, 15);
    shuffleSw = lv_switch_create(c);
    lv_obj_set_size(shuffleSw, 40, 22);
    lv_obj_set_pos(shuffleSw, 248, 11);
    styleSwitch(shuffleSw);
    lv_obj_add_event_cb(shuffleSw, shuffleChangedCb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *c2 = settingsCard(parent, 56);
    lv_obj_t *ic = label(c2, LV_SYMBOL_PLAY, T_ACCENT, &lv_font_montserrat_16);
    lv_obj_set_pos(ic, 16, 18);
    lv_obj_t *t3 = label(c2, "Resume prompt", T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t3, 42, 10);
    lv_obj_t *s3 = label(c2, "Ask before continuing a stopped clip", T_SUB, &lv_font_montserrat_12);
    lv_obj_set_pos(s3, 42, 30);
    resumeSw = lv_switch_create(c2);
    lv_obj_set_size(resumeSw, 40, 22);
    lv_obj_set_pos(resumeSw, 248, 16);
    styleSwitch(resumeSw);
    lv_obj_add_event_cb(resumeSw, resumeChangedCb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void buildSleepRow(lv_obj_t *parent) {
    lv_obj_t *c = settingsCard(parent, 72);

    lv_obj_t *t = label(c, "Screen off when idle", T_TEXT, &lv_font_montserrat_12);
    lv_obj_set_pos(t, 16, 12);

    sleepSw = lv_switch_create(c);
    lv_obj_set_size(sleepSw, 44, 24);
    lv_obj_align(sleepSw, LV_ALIGN_TOP_RIGHT, -16, 6);
    lv_obj_set_style_bg_color(sleepSw, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sleepSw, T_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sleepSw, T_TEXT, LV_PART_KNOB);
    lv_obj_add_event_cb(sleepSw, sleepSwitchCb, LV_EVENT_VALUE_CHANGED, NULL);

    static const char *TXT[4] = {"1m", "2m", "5m", "10m"};
    for (int k = 0; k < 4; k++) {
        lv_obj_t *b = lv_btn_create(c);
        lv_obj_set_size(b, 38, 26);
        lv_obj_set_pos(b, 120 + k * 42, 38);
        lv_obj_set_style_radius(b, 7, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, sleepChoiceCb, LV_EVENT_CLICKED, (void *)(intptr_t)k);

        lv_obj_t *l = label(b, TXT[k], T_TEXT, &lv_font_montserrat_12);
        lv_obj_center(l);
        sleepBtns[k] = b;
    }
    styleSleep(sleepSel());
}

static void resetDefaultsCb(lv_event_t *e) {
    brightness = 220;
    volume     = 75;
    loopMode   = false;
    shuffleOn  = false;
    boostOn    = false;

    saveSetting("bright", brightness);
    saveSetting("vol", volume);
    saveFlag("loop", loopMode);
    saveFlag("shuf", shuffleOn);
    saveFlag("boost", boostOn);

    applyBrightness();
    audio.setVolume(volume);
    audio.setBoost(false);
    player.setLoop(false);

    lv_slider_set_value(brightSlider, brightness, LV_ANIM_OFF);
    lv_slider_set_value(volSlider, volume, LV_ANIM_OFF);
    updateBrightLabel();
    updateVolLabel();
    lv_obj_clear_state(loopSw, LV_STATE_CHECKED);
    lv_obj_clear_state(shuffleSw, LV_STATE_CHECKED);
    lv_obj_clear_state(boostSw, LV_STATE_CHECKED);
    resumePromptOn = true;
    saveFlag("rprompt", true);
    lv_obj_add_state(resumeSw, LV_STATE_CHECKED);
    setHideChoice(1);
    sleepMin = 2;
    saveSetting("sleep", sleepMin);
    styleSleep(1);

    sdCapHz = SD_SPI_HZ;          // forget a learned SD speed cap too
    prefs.begin(NVS_NS, false);
    if (prefs.isKey("sdhz")) prefs.remove("sdhz");
    prefs.end();

    lv_obj_t *l = lv_obj_get_child(lv_event_get_target(e), 0);
    if (l) lv_label_set_text(l, "Defaults restored");
}

// ---- tabs ------------------------------------------------------------
static void switchTab(int i) {
    settingsTab = i;
    for (int k = 0; k < 4; k++) {
        bool on = (k == i);
        lv_obj_set_style_bg_color(tabBtns[k], on ? T_ACCENT : T_SURFACE2, 0);
        lv_obj_set_style_border_color(tabBtns[k], on ? T_ACCENT : T_LINE, 0);
        lv_obj_set_style_text_color(tabLabels[k], on ? lv_color_hex(0x061018) : T_SUB, 0);
        if (on) lv_obj_clear_flag(settingsPages[k], LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(settingsPages[k], LV_OBJ_FLAG_HIDDEN);
    }
}

static void tabCb(lv_event_t *e) {
    switchTab((int)(intptr_t)lv_event_get_user_data(e));
}

static void buildSettings() {
    scrSettings = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scrSettings, T_BG, 0);
    lv_obj_set_style_bg_opa(scrSettings, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scrSettings, 0, 0);
    lv_obj_clear_flag(scrSettings, LV_OBJ_FLAG_SCROLLABLE);

    // header
    lv_obj_t *head = lv_obj_create(scrSettings);
    lv_obj_set_size(head, SCR_W, 42);
    lv_obj_set_style_bg_color(head, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(head, 1, 0);
    lv_obj_set_style_border_side(head, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(head, T_LINE, 0);
    lv_obj_set_style_radius(head, 0, 0);
    lv_obj_set_style_pad_all(head, 0, 0);
    lv_obj_clear_flag(head, LV_OBJ_FLAG_SCROLLABLE);

    iconButton(head, LV_SYMBOL_LEFT, 8, 8, 34, 26, backToLibraryCb);
    lv_obj_t *t = label(head, "Settings", T_TEXT, &lv_font_montserrat_16);
    lv_obj_set_pos(t, 52, 11);

    // tab strip - 4 px clear of the header rule
    static const char *TAB_TEXT[4] = {"Picture", "Sound", "Playback", "System"};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_obj_create(scrSettings);
        lv_obj_set_size(b, 72, 26);
        lv_obj_set_pos(b, 10 + i * 76, 46);
        lv_obj_set_style_bg_color(b, T_SURFACE2, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(b, T_LINE, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_radius(b, 7, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(b, tabCb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *tl = label(b, TAB_TEXT[i], T_SUB, &lv_font_montserrat_12);
        lv_obj_center(tl);
        tabBtns[i] = b;
        tabLabels[i] = tl;
    }

    // pages
    for (int i = 0; i < 4; i++) {
        lv_obj_t *p = lv_obj_create(scrSettings);
        lv_obj_set_size(p, SCR_W, SCR_H - 74);
        lv_obj_set_pos(p, 0, 74);
        lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(p, 0, 0);
        lv_obj_set_style_radius(p, 0, 0);
        lv_obj_set_style_pad_all(p, 10, 0);
        lv_obj_set_style_pad_row(p, 6, 0);
        lv_obj_set_layout(p, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_scroll_dir(p, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_add_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        settingsPages[i] = p;
    }

    // --- Picture ---
    sliderCard(settingsPages[0], "Brightness", T_ACCENT, &brightVal, &brightSlider);
    lv_slider_set_range(brightSlider, 20, 255);
    lv_slider_set_value(brightSlider, brightness, LV_ANIM_OFF);
    lv_obj_add_event_cb(brightSlider, brightChangedCb, LV_EVENT_VALUE_CHANGED, NULL);
    buildHideRow(settingsPages[0]);

    // --- Sound ---
    sliderCard(settingsPages[1], "Volume", T_ACCENT, &volVal, &volSlider);
    lv_slider_set_range(volSlider, 0, 100);
    lv_slider_set_value(volSlider, volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(volSlider, volChangedCb, LV_EVENT_VALUE_CHANGED, NULL);
    switchCard(settingsPages[1], LV_SYMBOL_VOLUME_MAX, "Boost quiet audio  +4 dB", &boostSw);
    lv_obj_add_event_cb(boostSw, boostChangedCb, LV_EVENT_VALUE_CHANGED, NULL);

    // --- Playback ---
    buildPlaybackRow(settingsPages[2]);
    buildSleepRow(settingsPages[2]);

    // --- System ---
    infoCard(settingsPages[3], LV_SYMBOL_SD_CARD, "");
    storageLbl = infoLast;
    updateStorageLabel();
    infoCard(settingsPages[3], LV_SYMBOL_VIDEO, APP_NAME "  " APP_VERSION);

    lv_obj_t *reset = settingsCard(settingsPages[3], 44);
    lv_obj_set_style_bg_color(reset, T_BG, 0);
    lv_obj_set_style_border_color(reset, T_DANGER, 0);
    lv_obj_add_flag(reset, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(reset, T_SURFACE, LV_STATE_PRESSED);
    lv_obj_add_event_cb(reset, resetDefaultsCb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = label(reset, "Restore defaults", T_DANGER, &lv_font_montserrat_12);
    lv_obj_center(rl);

    updateBrightLabel();
    updateVolLabel();
    switchTab(0);
}

static void openSettingsCb(lv_event_t *e) {
    if (!scrSettings) return;
    updateStorageLabel();
    lv_slider_set_value(brightSlider, brightness, LV_ANIM_OFF);
    lv_slider_set_value(volSlider, volume, LV_ANIM_OFF);
    updateBrightLabel();
    updateVolLabel();

    if (loopMode) lv_obj_add_state(loopSw, LV_STATE_CHECKED);
    else lv_obj_clear_state(loopSw, LV_STATE_CHECKED);
    if (shuffleOn) lv_obj_add_state(shuffleSw, LV_STATE_CHECKED);
    else lv_obj_clear_state(shuffleSw, LV_STATE_CHECKED);
    if (boostOn) lv_obj_add_state(boostSw, LV_STATE_CHECKED);
    else lv_obj_clear_state(boostSw, LV_STATE_CHECKED);
    if (resumePromptOn) lv_obj_add_state(resumeSw, LV_STATE_CHECKED);
    else lv_obj_clear_state(resumeSw, LV_STATE_CHECKED);

    setHideChoice(hideSec == 5 ? 0 : hideSec == 20 ? 2 : 1);
    if (sleepOn) lv_obj_add_state(sleepSw, LV_STATE_CHECKED);
    else lv_obj_clear_state(sleepSw, LV_STATE_CHECKED);
    styleSleep(sleepSel());

    lv_scr_load(scrSettings);
}

// ---------------------------------------------------------------------
//  delete confirmation (long press on a library row)
// ---------------------------------------------------------------------
static void closeDlg() {
    if (dlgLayer) {
        lv_obj_del(dlgLayer);
        dlgLayer = nullptr;
    }
}

static void dlgCancelCb(lv_event_t *e) {
    closeDlg();
}

static bool deleteFileAt(int idx) {
    if (idx < 0 || idx >= fileCount) return false;

    String name = files[idx].name;
    String path = "/" + name;
    uint32_t sz = files[idx].size;
    bool ok = SD.remove(path.c_str());
    Serial.printf("delete: %s -> %s\n", name.c_str(), ok ? "ok" : "failed");

    if (ok) {
        sdFreeB += sz;
        AviThumb::removeCache(name.c_str());
        if (files[idx].thumb) { free(files[idx].thumb); files[idx].thumb = nullptr; }

        for (int i = idx; i < fileCount - 1; i++) {
            files[i] = files[i + 1];
        }
        fileCount--;
        if (fileCount < 0) fileCount = 0;
        files[fileCount].name = "";
        files[fileCount].thumb = nullptr;
        memset(&files[fileCount].dsc, 0, sizeof(lv_img_dsc_t));

        if (currentIndex == idx) currentIndex = fileCount ? (idx < fileCount ? idx : fileCount - 1) : -1;
        else if (currentIndex > idx) currentIndex--;
    }
    return ok;
}

static void dlgDeleteCb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    deleteFileAt(idx);
    closeDlg();
    refreshLibrary();
}

static void showDeleteDlg(int idx) {
    if (idx < 0 || idx >= fileCount || dlgLayer) return;

    dlgLayer = lv_obj_create(lv_layer_top());
    lv_obj_set_size(dlgLayer, SCR_W, SCR_H);
    lv_obj_set_pos(dlgLayer, 0, 0);
    lv_obj_set_style_bg_color(dlgLayer, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(dlgLayer, LV_OPA_60, 0);
    lv_obj_set_style_border_width(dlgLayer, 0, 0);
    lv_obj_set_style_radius(dlgLayer, 0, 0);
    lv_obj_set_style_pad_all(dlgLayer, 0, 0);
    lv_obj_clear_flag(dlgLayer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *box = lv_obj_create(dlgLayer);
    lv_obj_set_size(box, 284, 136);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, T_LINE, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 12, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = label(box, "Delete video?", T_TEXT, &lv_font_montserrat_16);
    lv_obj_set_pos(t, 16, 12);

    lv_obj_t *n = label(box, files[idx].name.c_str(), T_SUB, &lv_font_montserrat_12);
    lv_obj_set_pos(n, 16, 38);
    lv_obj_set_size(n, 252, 34);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);

    lv_obj_t *cancel = lv_btn_create(box);
    lv_obj_set_size(cancel, 118, 38);
    lv_obj_set_pos(cancel, 16, 84);
    lv_obj_set_style_bg_color(cancel, T_SURFACE2, 0);
    lv_obj_set_style_border_color(cancel, T_LINE, 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_set_style_radius(cancel, 8, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_add_event_cb(cancel, dlgCancelCb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = label(cancel, "Cancel", T_TEXT, &lv_font_montserrat_12);
    lv_obj_center(cl);

    lv_obj_t *del = lv_btn_create(box);
    lv_obj_set_size(del, 118, 38);
    lv_obj_set_pos(del, 150, 84);
    lv_obj_set_style_bg_color(del, T_DANGER, 0);
    lv_obj_set_style_border_width(del, 0, 0);
    lv_obj_set_style_radius(del, 8, 0);
    lv_obj_set_style_shadow_width(del, 0, 0);
    lv_obj_add_event_cb(del, dlgDeleteCb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    lv_obj_t *dl = label(del, "Delete", lv_color_hex(0x1A0A0A), &lv_font_montserrat_12);
    lv_obj_center(dl);
}

static void rowLongCb(lv_event_t *e) {
    swallowClickUntil = millis() + 800;   // eat the release click
    showDeleteDlg(rowIndexOf(e));
}




// ---------------------------------------------------------------------
//  message screen
// ---------------------------------------------------------------------
static void msgBackCb(lv_event_t *e) {
    if (msgNoCard) return;                 // the slot is watched; nothing to tap
    lv_scr_load(scrLibrary);
    // Coming back from "No SD card" / "Card read error": try the card again
    // so reseating it does not need a power cycle. Deferred to loop()
    // because rebuilding the library must not run inside an LVGL callback.
    if (sdMountedHz == 0 || fileCount == 0) pendingCardRecover = true;
}

static void buildMessage() {
    scrMessage = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scrMessage, T_BG, 0);
    lv_obj_set_style_bg_opa(scrMessage, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scrMessage, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scrMessage, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrMessage, msgBackCb, LV_EVENT_CLICKED, NULL);

    msgLabel = label(scrMessage, "", T_DANGER, &lv_font_montserrat_16);
    lv_obj_set_style_text_align(msgLabel, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(msgLabel, SCR_W - 40);
    lv_label_set_long_mode(msgLabel, LV_LABEL_LONG_WRAP);
    lv_obj_align(msgLabel, LV_ALIGN_CENTER, 0, -22);

    msgSub = label(scrMessage, "", T_SUB, &lv_font_montserrat_12);
    lv_obj_set_style_text_align(msgSub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(msgSub, SCR_W - 40);
    lv_label_set_long_mode(msgSub, LV_LABEL_LONG_WRAP);
    lv_obj_align(msgSub, LV_ALIGN_CENTER, 0, 20);

    msgHint = label(scrMessage, "Tap to continue", T_SUB, &lv_font_montserrat_12);
    lv_obj_align(msgHint, LV_ALIGN_BOTTOM_MID, 0, -22);
}

static void showMessage(const char *title, const char *detail) {
    msgNoCard = false;
    lv_label_set_text(msgLabel, title);
    lv_label_set_text(msgSub, detail);
    lv_label_set_text(msgHint, "Tap to continue");
    lv_obj_align(msgHint, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_scr_load(scrMessage);
}

// Hot-plug wait: loop() probes the slot and loads the library by itself.
static void showNoCard() {
    msgNoCard = true;
    lv_label_set_text(msgLabel, LV_SYMBOL_SD_CARD "  Insert SD card");
    lv_label_set_text(msgSub, "FAT32 card with .avi files in the root");
    lv_label_set_text(msgHint, "Waiting for card - it loads automatically");
    lv_obj_align(msgHint, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_scr_load(scrMessage);
}

// ---------------------------------------------------------------------
//  splash
// ---------------------------------------------------------------------
static void buildSplash() {
    scrSplash = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scrSplash, T_BG, 0);
    lv_obj_set_style_bg_opa(scrSplash, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scrSplash, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *mark = lv_obj_create(scrSplash);
    lv_obj_set_size(mark, 58, 58);
    lv_obj_align(mark, LV_ALIGN_CENTER, 0, -36);
    lv_obj_set_style_radius(mark, 16, 0);
    lv_obj_set_style_bg_color(mark, T_ACCENT, 0);
    lv_obj_set_style_border_width(mark, 0, 0);
    lv_obj_clear_flag(mark, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *mi = label(mark, LV_SYMBOL_PLAY, lv_color_hex(0x061018), &lv_font_montserrat_28);
    lv_obj_center(mi);

    lv_obj_t *name = label(scrSplash, APP_NAME, T_TEXT, &lv_font_montserrat_28);
    lv_obj_align(name, LV_ALIGN_CENTER, 0, 24);

    lv_obj_t *sub = label(scrSplash, APP_TAGLINE, T_SUB, &lv_font_montserrat_12);
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 50);

    splashBar = lv_bar_create(scrSplash);
    lv_obj_set_size(splashBar, 120, 4);
    lv_obj_align(splashBar, LV_ALIGN_CENTER, 0, 78);
    lv_bar_set_range(splashBar, 0, 100);
    lv_obj_set_style_bg_color(splashBar, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(splashBar, T_ACCENT, LV_PART_INDICATOR);
}

// =====================================================================
//  PLAYER - raw drawing, LVGL is parked while this runs
//
//    tap                  -> controls (video freezes; a frame push would
//                            erase anything drawn over moving video)
//    double tap left/right -> -10 s / +10 s
//    double tap middle     -> pause, controls stay
//    drag left half        -> brightness
//    drag right half       -> volume
//    drag sideways         -> seek
//
//  Nothing pauses on a press any more. The decoder only stops once a
//  gesture or a resolved tap needs the frame held, so a noisy touch
//  sample cannot stop playback.
//
//  Bands (320x240), no two layers share pixels:
//     0 .. 25    top bar    back, scrolling name, zoom
//    26 .. 165   video      untouched while playing
//   166 .. 239   controls   seek track, times, five buttons
// =====================================================================
#define TOP_H   28
#define BOT_Y   166
#define SEEK_Y  176
#define BTN_Y   198
#define BTN_H   34

struct Rect { int x, y, w, h; };

static const Rect R_BACK  = {  4,  4, 30, 20 };
static const Rect R_TITLE = { 40,  2, 188, 24 };
static const Rect R_ZOOM  = {266,  4, 50, 20 };
static const Rect R_LOCK  = {232,  4, 30, 20 };

// Finger-sized hit areas; the chips stay visually small.
static const Rect R_ZOOM_HIT = {254,  0, 64, 28 };
static const Rect R_LOCK_HIT = {224,  0, 44, 28 };

static const Rect R_PREV  = { 32, BTN_Y, 40, BTN_H };
static const Rect R_B10   = { 78, BTN_Y, 48, BTN_H };
static const Rect R_PLAY  = {132, BTN_Y, 56, BTN_H };
static const Rect R_F10   = {194, BTN_Y, 48, BTN_H };
static const Rect R_NEXT  = {248, BTN_Y, 40, BTN_H };

static const Rect R_SEEK  = {  8, SEEK_Y - 9, 304, 24 };



// title marquee
static int      titleW = 0;
static int      titleScroll = 0;
static uint32_t titleNext = 0;

// gesture state
enum { G_NONE, G_BRIGHT, G_VOL, G_SEEK };
static bool     touching = false;
static int      pressX = 0, pressY = 0;
static uint32_t pressMs = 0;
static int      gesture = G_NONE;

static bool     freshTap = false;      // set by showOverlay for the dbl-tap window
static uint32_t lastShowMs = 0;

static int      startVol = 0;          // value at gesture start (never re-added)
static int      startBrightPct = 0;

static float    seekPreview = -1.0f;

static uint32_t pillUntil = 0;

static bool hit(const Rect &r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void fmtTime(char *out, size_t n, float sec) {
    if (sec < 0) sec = 0;
    int s = (int)(sec + 0.5f);
    snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

// ---------------------------------------------------------------------
//  icons - drawn, not font glyphs, so they read the same at any size
// ---------------------------------------------------------------------
static void thickLine(int x1, int y1, int x2, int y2, int w, uint16_t c) {
    for (int i = -(w / 2); i <= (w / 2); i++) tft.drawLine(x1, y1 + i, x2, y2 + i, c);
}

static void iconPlay(int cx, int cy, uint16_t c) {
    tft.fillTriangle(cx - 5, cy - 7, cx - 5, cy + 7, cx + 8, cy, c);
}

static void iconPrev(int cx, int cy, uint16_t c) {
    tft.fillRect(cx - 8, cy - 6, 3, 12, c);                                  // bar
    tft.fillTriangle(cx + 7, cy - 6, cx + 7, cy + 6, cx - 4, cy, c);         // points left
}

static void iconNext(int cx, int cy, uint16_t c) {
    tft.fillRect(cx + 5, cy - 6, 3, 12, c);                                  // bar
    tft.fillTriangle(cx - 7, cy - 6, cx - 7, cy + 6, cx + 4, cy, c);         // points right
}

static void iconBack(int cx, int cy, uint16_t c) {
    thickLine(cx + 4, cy - 6, cx - 4, cy, 3, c);
    thickLine(cx - 4, cy, cx + 4, cy + 6, 3, c);
}

// Padlock made from three rounded rectangles: shackle, hole, body.
// Simple shapes read cleanly at 15 px on the chip and 30 px on the card.
static void drawLockGlyph(int cx, int cy, uint16_t c, int s, uint16_t bg) {
    const int ox = cx - 5 * s, oy = cy - 6 * s, ow = 10 * s, oh = 7 * s;
    const int ix = cx - 3 * s, iy = cy - 4 * s, iw = 6 * s, ih = 7 * s;
    const int bx = cx - 7 * s, by = cy + s, bw = 14 * s, bh = 8 * s;

    tft.fillRoundRect(ox, oy, ow, oh, 4 * s, c);      // shackle
    tft.fillRoundRect(ix, iy, iw, ih, 3 * s, bg);     // hollow it out
    tft.fillRoundRect(bx, by, bw, bh, 2 * s, c);      // body over the gap

    const int ky = by + 3 * s;
    tft.fillCircle(cx, ky, s, bg);
    tft.fillRect(cx - (s > 1 ? 1 : 0), ky, s > 1 ? 2 : 1, 2 * s, bg);
}

// ---------------------------------------------------------------------
//  player chrome
// ---------------------------------------------------------------------
static void drawTitle() {
    const char *name = (currentIndex >= 0 && currentIndex < fileCount)
                           ? files[currentIndex].name.c_str() : APP_NAME;

    tft.setViewport(R_TITLE.x, R_TITLE.y, R_TITLE.w, R_TITLE.h, false);
    tft.fillRect(R_TITLE.x, R_TITLE.y, R_TITLE.w, R_TITLE.h, RC_PANEL);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL);
    tft.drawString(name, R_TITLE.x + 2 - titleScroll, R_TITLE.y + R_TITLE.h / 2, 2);
    tft.setTextDatum(TL_DATUM);
    tft.resetViewport();
}

static void drawTopBar() {
    tft.fillRect(0, 0, SCR_W, TOP_H, RC_PANEL);
    tft.drawFastHLine(0, TOP_H - 1, SCR_W, RC_LINE);

    // back
    iconBack(R_BACK.x + R_BACK.w / 2, R_BACK.y + R_BACK.h / 2, RC_TEXT);

    // lock chip
    tft.fillRoundRect(R_LOCK.x, R_LOCK.y, R_LOCK.w, R_LOCK.h, 5, RC_PANEL2);
    tft.drawRoundRect(R_LOCK.x, R_LOCK.y, R_LOCK.w, R_LOCK.h, 5, RC_LINE);
    drawLockGlyph(R_LOCK.x + R_LOCK.w / 2, R_LOCK.y + R_LOCK.h / 2, RC_TEXT, 1, RC_PANEL2);

    // zoom chip
    tft.fillRoundRect(R_ZOOM.x, R_ZOOM.y, R_ZOOM.w, R_ZOOM.h, 6, RC_PANEL2);
    tft.drawRoundRect(R_ZOOM.x, R_ZOOM.y, R_ZOOM.w, R_ZOOM.h, 6, RC_LINE);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    char zl[8];
    zoomPctLabel(zl, sizeof(zl));
    tft.drawString(zl, R_ZOOM.x + R_ZOOM.w / 2, R_ZOOM.y + R_ZOOM.h / 2, 2);
    tft.setTextDatum(TL_DATUM);

    titleScroll = 0;
    titleNext = millis() + 900;
    const char *name = (currentIndex >= 0 && currentIndex < fileCount)
                           ? files[currentIndex].name.c_str() : APP_NAME;
    titleW = tft.textWidth(name, 2);
    drawTitle();
}

static void drawSeekArea(float pos) {
    const int bx = 8, bw = SCR_W - 16, by = SEEK_Y;

    // Erase the knob's whole travel (it overhangs the track ends by its
    // radius) and the time row: shorter strings used to leave stale digits.
    tft.fillRect(0, by - 9, SCR_W, BTN_Y - (by - 9), RC_PANEL);
    tft.fillRoundRect(bx, by, bw, 5, 2, RC_TRACK);

    float dur = player.duration();
    float p = (dur > 0.01f) ? pos / dur : 0.0f;
    if (p < 0) p = 0;
    if (p > 1) p = 1;

    int fw = (int)((float)bw * p);
    if (fw > 3) tft.fillRoundRect(bx, by, fw, 5, 2, RC_ACCENT);

    int kx = bx + fw;
    tft.fillCircle(kx, by + 2, 7, RC_PANEL);      // gap ring
    tft.fillCircle(kx, by + 2, 6, RC_TEXT);
    tft.fillCircle(kx, by + 2, 3, RC_ACCENT);

    char cur[16], tot[16];
    fmtTime(cur, sizeof(cur), pos);
    fmtTime(tot, sizeof(tot), dur);

    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(RC_SUB, RC_PANEL);
    tft.drawString(cur, bx, by + 17, 1);
    tft.setTextDatum(MR_DATUM);
    tft.drawString(tot, bx + bw, by + 17, 1);
    tft.setTextDatum(TL_DATUM);
}

static void drawButtons() {
    // The chrome only exists while the frame is held, so the transport
    // button always means "play": pressing it resumes and hides the chrome.

    // prev / next
    tft.fillRoundRect(R_PREV.x, R_PREV.y, R_PREV.w, R_PREV.h, 8, RC_PANEL2);
    tft.drawRoundRect(R_PREV.x, R_PREV.y, R_PREV.w, R_PREV.h, 8, RC_LINE);
    iconPrev(R_PREV.x + R_PREV.w / 2, R_PREV.y + R_PREV.h / 2, RC_TEXT);

    tft.fillRoundRect(R_NEXT.x, R_NEXT.y, R_NEXT.w, R_NEXT.h, 8, RC_PANEL2);
    tft.drawRoundRect(R_NEXT.x, R_NEXT.y, R_NEXT.w, R_NEXT.h, 8, RC_LINE);
    iconNext(R_NEXT.x + R_NEXT.w / 2, R_NEXT.y + R_NEXT.h / 2, RC_TEXT);

    // +-10
    tft.fillRoundRect(R_B10.x, R_B10.y, R_B10.w, R_B10.h, 8, RC_PANEL2);
    tft.drawRoundRect(R_B10.x, R_B10.y, R_B10.w, R_B10.h, 8, RC_LINE);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString("-10", R_B10.x + R_B10.w / 2, R_B10.y + R_B10.h / 2, 2);

    tft.fillRoundRect(R_F10.x, R_F10.y, R_F10.w, R_F10.h, 8, RC_PANEL2);
    tft.drawRoundRect(R_F10.x, R_F10.y, R_F10.w, R_F10.h, 8, RC_LINE);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString("+10", R_F10.x + R_F10.w / 2, R_F10.y + R_F10.h / 2, 2);

    // play / pause - accent capsule
    tft.fillRoundRect(R_PLAY.x, R_PLAY.y, R_PLAY.w, R_PLAY.h, 8, RC_ACCENT);
    iconPlay(R_PLAY.x + R_PLAY.w / 2, R_PLAY.y + R_PLAY.h / 2, RC_BG);

    tft.setTextDatum(TL_DATUM);
}

static void drawOverlay() {
    drawTopBar();

    tft.fillRect(0, BOT_Y, SCR_W, SCR_H - BOT_Y, RC_PANEL);
    tft.drawFastHLine(0, BOT_Y, SCR_W, RC_LINE);

    drawSeekArea(seekPreview >= 0.0f ? seekPreview : player.position());
    drawButtons();
}

// ---------------------------------------------------------------------
//  vertical slider - static card drawn once, then only the parts that
//  change, which is what stops the flicker
// ---------------------------------------------------------------------
static const int VS_W = 56, VS_H = 136, VS_TOP = 52;
static const int VS_TRACK_TOP = VS_TOP + 28;
static const int VS_TRACK_H = 64;

static bool     vsOpen = false;
static int      vsCx = 0;
static int      vsPct = -1;
static uint16_t vsColor = RC_ACCENT;

static void vsDrawCard(int cx, const char *tag, uint16_t color) {
    vsOpen = true;
    vsCx = cx;
    vsPct = -1;
    vsColor = color;

    tft.fillRoundRect(cx - VS_W / 2, VS_TOP, VS_W, VS_H, 10, RC_PANEL2);
    tft.drawRoundRect(cx - VS_W / 2, VS_TOP, VS_W, VS_H, 10, RC_LINE);

    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_SUB, RC_PANEL2);
    tft.drawString(tag, cx, VS_TOP + 14, 1);
    tft.setTextDatum(TL_DATUM);

    tft.fillRoundRect(cx - 6, VS_TRACK_TOP, 12, VS_TRACK_H, 6, RC_TRACK);
}

static void vsDrawValue(int pct) {
    if (!vsOpen) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (pct == vsPct) return;
    vsPct = pct;

    const int cx = vsCx;
    const int top = VS_TRACK_TOP;
    const int h = VS_TRACK_H;

    tft.fillRoundRect(cx - 6, top, 12, h, 6, RC_TRACK);

    int ky = top + h - (h * pct) / 100;
    if (pct > 0) tft.fillRoundRect(cx - 6, ky, 12, (top + h) - ky, 6, vsColor);

    tft.fillCircle(cx, ky, 9, RC_PANEL2);
    tft.fillCircle(cx, ky, 7, RC_TEXT);
    tft.fillCircle(cx, ky, 4, vsColor);

    char b[8];
    snprintf(b, sizeof(b), "%d%%", pct);
    tft.fillRect(cx - 24, VS_TOP + VS_H - 30, 48, 20, RC_PANEL2);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString(b, cx, VS_TOP + VS_H - 20, 2);
    tft.setTextDatum(TL_DATUM);
}

static void vsClose() {
    vsOpen = false;
    vsPct = -1;
}

// ---------------------------------------------------------------------
//  transient pill (double-tap feedback)
// ---------------------------------------------------------------------
static void drawPill(const char *txt) {
    const int pw = 92, ph = 36;
    const int px = SCR_W / 2 - pw / 2, py = 92;
    tft.fillRoundRect(px, py, pw, ph, 10, RC_PANEL2);
    tft.drawRoundRect(px, py, pw, ph, 10, RC_LINE);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL2);
    tft.drawString(txt, SCR_W / 2, py + ph / 2, 2);
    tft.setTextDatum(TL_DATUM);
}

static void showPill(const char *txt) {
    drawPill(txt);
    pillUntil = millis() + 800;
}

// ---------------------------------------------------------------------
//  overlay visibility
// ---------------------------------------------------------------------
// Hide the chrome and STAY paused. This is what the "hide controls" timer
// calls, and it used to resume playback - so a pause silently expired after
// 5-20 s. Resuming is now only ever an explicit press of the play button.
static bool pausedBadge = false;

// Small play badge over the frozen frame, drawn only when the chrome hides
// while paused, so a held frame never looks like a hung player.
static void drawPausedBadge() {
    // The chrome is hidden here, so the frame fills the panel: the true
    // centre is SCR_H/2, not the middle of the video band.
    const int cx = SCR_W / 2, cy = SCR_H / 2;
    tft.fillCircle(cx, cy, 26, RC_PANEL2);
    tft.drawCircle(cx, cy, 26, RC_LINE);
    iconPlay(cx + 1, cy, RC_TEXT);
    pausedBadge = true;
}

static void hideOverlay() {
    if (!overlay) return;
    Serial.println("ui: chrome off (paused)");
    overlay = false;
    freshTap = false;
    seekPreview = -1.0f;
    vsClose();
    player.redraw();
    drawPausedBadge();
}

// ---------------------------------------------------------------------
//  control lock
// ---------------------------------------------------------------------
static void drawLockCard() {
    tft.fillRoundRect(56, 60, 208, 120, 12, RC_PANEL);
    tft.drawRoundRect(56, 60, 208, 120, 12, RC_LINE);

    drawLockGlyph(160, 106, RC_ACCENT, 2, RC_PANEL);

    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(RC_TEXT, RC_PANEL);
    tft.drawString("Locked", 160, 138, 2);
    tft.setTextColor(RC_SUB, RC_PANEL);
    tft.drawString("Tap to unlock", 160, 158, 1);
    tft.setTextDatum(TL_DATUM);
}

static void unlockPlayer();

static void handleLockedTap() {
    if (!lockCardShown) {
        if (player.playing()) player.pause();
        audio.flush();
        drawLockCard();
        lockCardShown = true;
        Serial.println("ui: locked card");
    } else {
        unlockPlayer();
    }
}

static void unlockPlayer() {
    Serial.println("ui: unlocked");
    locked = false;
    lockCardShown = false;
    touching = false;
    ignoreTouchUntil = millis() + 250;
    player.redraw();
    player.play();
    resumeAfter = true;
}

// Play button / BOOT resume: hide the chrome and run the decoder.
static void resumePlayback() {
    Serial.println("ui: resume");
    pausedBadge = false;
    if (overlay) {
        overlay = false;
        freshTap = false;
        seekPreview = -1.0f;
        vsClose();
        player.redraw();
    }
    player.play();
    resumeAfter = true;
}

static void showOverlay() {
    if (pausedBadge) { pausedBadge = false; player.redraw(); }
    overlay = true;
    Serial.printf("ui: chrome on %u\n", (unsigned)millis());
    overlayAt = millis();
    lastShowMs = millis();
    drawOverlay();
}

//  Scale for each mode, relative to the source size:
//    FIT   whole frame, as large as it fits     min(320/w, 240/h)
//    FILL  screen covered, edges cropped        max(320/w, 240/h)
//    1.5x  1.5 x the fitted size                fit * 1.5
//
//  FIT used to be a hard 1.0, so a 240x180 clip stayed 240x180 in the
//  middle of the screen, and for a 320x240 file FILL computed the same
//  scale as FIT - which is why two of the three clicks did nothing.
static float zoomScale(uint8_t idx) {
    float w = (float)player.width();
    float h = (float)player.height();
    if (w < 1.0f || h < 1.0f) return 1.0f;

    float rx = (float)SCR_W / w;
    float ry = (float)SCR_H / h;
    float fit  = rx < ry ? rx : ry;
    float fill = rx > ry ? rx : ry;

    if (idx == 0) return fit;
    if (idx == 1) return fill;
    return fit * 1.5f;
}

static void setZoomIdx(uint8_t idx) {
    zoomIdx = (uint8_t)(idx % 3);
    if (!player.isOpen() || player.width() == 0 || player.height() == 0) return;
    player.setZoom(zoomScale(zoomIdx));
}

// Cycle through every zoom level that is actually distinct for this file.
// A padded 4:3 clip has fit == fill, so FILL was a dead click; now the
// cycle goes 100% -> 125% -> 150% and skips anything that would not move.
static void cycleZoom() {
    if (!player.isOpen()) return;

    const float fit  = zoomScale(0);
    const float fill = zoomScale(1);

    float cand[4] = { fit, fit * 1.25f, fill, 1.5f };
    for (int i = 0; i < 3; i++)
        for (int j = i + 1; j < 4; j++)
            if (cand[j] < cand[i]) { float t = cand[i]; cand[i] = cand[j]; cand[j] = t; }

    const float cur = player.zoom();
    float next = cand[0];
    for (int i = 0; i < 4; i++) {
        if (cand[i] > cur + 0.02f) { next = cand[i]; break; }
    }

    player.setZoom(next);

    // keep the settings presets in sync when we land on one of them
    if (fabsf(next - fit) < 0.03f) zoomIdx = 0;
    else if (next > 1.47f && next < 1.53f) zoomIdx = 2;
    else if (next > fill - 0.03f && next < fill + 0.03f) zoomIdx = 1;
}

static void zoomPctLabel(char *out, size_t n) {
    snprintf(out, n, "%d%%", (int)(player.zoom() * 100.0f + 0.5f));
}

// ---------------------------------------------------------------------
//  playback control
// ---------------------------------------------------------------------
// ---------------------------------------------------------------------
//  card mount / recovery
//
//  The SD module on this bench setup occasionally drops CMD13 during a
//  long read (contact or signal integrity). A failed read now ends the
//  clip, remounts the card and rebuilds the library, so the next tap
//  works without a power cycle.
// ---------------------------------------------------------------------
static bool sdReadyNow() { return sdReady; }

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

    // 4 MHz first, then lower rungs. Higher rates mount but the card drops
    // off the bus after ~30 s of sustained reads on this wiring.
    uint32_t rates[4];
    int n = sdRates(rates);
    if (quiet) n = 1;
    for (int i = 0; i < n; i++) {
        if (SD.begin(PIN_SD_CS, touchSPI, rates[i])) {
            sdMountedHz = rates[i];
            sdReady = true;
            Serial.printf("SD ok at %u kHz: %llu MB\n", (unsigned)(rates[i] / 1000),
                          SD.cardSize() / (1024ULL * 1024ULL));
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

static bool recoverCard() {
    // Scanning and thumbnails are one long operation with no loop passes;
    // disarm the watchdog so a big library cannot look like a hang.
    gWatchdogArmed = false;
    Serial.println("sd: recovering");

    bool ok = false;
    do {
        for (int i = 0; i < fileCount; i++) {
            if (files[i].thumb) { free(files[i].thumb); files[i].thumb = nullptr; }
        }

        SD.end();
        sdReady = false;
        delay(120);

        if (!mountSD()) {
            Serial.println("sd: remount failed");
            fileCount = 0;
            refreshLibrary();
            break;
        }

        if (!SD.exists("/mxplayer")) SD.mkdir("/mxplayer");
        if (!SD.exists("/mxplayer/thumbs")) SD.mkdir("/mxplayer/thumbs");
        scanLibrary();
        buildThumbs();
        refreshLibrary();
        Serial.printf("sd: recovered, %d video(s)\n", fileCount);
        ok = true;
    } while (0);

    gWatchdogArmed = true;
    return ok;
}

static void startVideo(int idx, float startAt) {
    if (idx < 0 || idx >= fileCount) return;

    // A resume prompt left on the top layer would pop back over the library
    // after this clip, so it is always dismissed here.
    closeResumeDlg();

    inPlayer = false;
    overlay = false;
    freshTap = false;
    gesture = G_NONE;
    touching = false;
    seekPreview = -1.0f;
    pillUntil = 0;
    vsClose();
    ignoreTouchUntil = millis() + 400;
    touchResetRequest = true;

    String path = "/" + files[idx].name;
    gLoopPhase = 5;                 // header parse / index build
    bool opened = player.open(path.c_str());
    gLoopPhase = 1;
    if (!opened) {
        // never leave the previous clip playing behind a message screen
        bool card = player.ioError();
        player.close();
        audio.end();
        inPlayer = false;
        if (card) {
            // Recovery touches the filesystem and rebuilds LVGL rows, so it
            // runs from loop() rather than inside a click callback.
            pendingCardRecover = true;
            showMessage("Card read error", "Reseat the card, then tap to retry");
        } else {
            showMessage("Cannot play", player.error());
        }
        return;
    }
    if (!audio.begin(player.audioRate(), player.audioChannels())) {
        player.close();
        showMessage("Audio init failed", "Check the MAX98357A wiring");
        return;
    }
    audio.flush();
    audio.setVolume(volume);

    currentIndex = idx;
    player.setLoop(loopMode);
    setZoomIdx(zoomIdx);
    locked = false;
    lockCardShown = false;
    if (startAt > 0.5f) player.seekTo(startAt);
    resumeAfter = true;

    player.play();
    inPlayer = true;

    Serial.printf("play[%d]: %s  %ux%u  %.1ffps  audio %uHz/%uch  %u frames\n",
                  idx, files[idx].name.c_str(), player.width(), player.height(),
                  player.fps(), player.audioRate(), player.audioChannels(),
                  player.frames());

    tft.fillScreen(RC_BG);
    player.tick();
}

static void exitPlayer() {
    Serial.println("ui: exit");
    savePosition();
    pausedBadge = false;
    locked = false;
    lockCardShown = false;
    audio.end();
    player.close();

    inPlayer = false;
    overlay = false;
    freshTap = false;
    gesture = G_NONE;
    touching = false;
    seekPreview = -1.0f;
    pillUntil = 0;
    vsClose();

    ignoreTouchUntil = millis() + 400;
    touchResetRequest = true;

    // The library screen is still LVGL's active screen, so lv_scr_load()
    // would do nothing and the raw panel would stay black. Invalidate it
    // and force a repaint instead.
    lv_scr_load(scrLibrary);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
}

// ---------------------------------------------------------------------
//  resume position (per file, keyed by a hash of the name)
// ---------------------------------------------------------------------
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
    else     prefs.remove(k);
    prefs.end();
}

// Called when leaving or switching a clip. Near the end the marker is
// cleared so the next open starts from the beginning.
static void savePosition() {
    if (!inPlayer || currentIndex < 0 || currentIndex >= fileCount) return;
    if (!player.isOpen()) return;

    float pos = player.position();
    float dur = player.duration();
    if (dur > 1.0f && pos > 3.0f && pos < dur - 5.0f) {
        saveResume(files[currentIndex].name, (uint32_t)pos);
        Serial.printf("resume: saved %us for %s\n", (unsigned)pos, files[currentIndex].name.c_str());
    } else {
        saveResume(files[currentIndex].name, 0);
        Serial.printf("resume: cleared for %s\n", files[currentIndex].name.c_str());
    }
}

// ---------------------------------------------------------------------
//  resume prompt
// ---------------------------------------------------------------------
static lv_obj_t *resumeDlg = nullptr;
static lv_obj_t *resumeStartBtn = nullptr;
static lv_obj_t *resumeGoBtn = nullptr;
static int resumeIdx = -1;
static uint32_t resumeSec = 0;

static void closeResumeDlg() {
    if (resumeDlg) {
        lv_obj_del(resumeDlg);
        resumeDlg = nullptr;
    }
    resumeStartBtn = nullptr;
    resumeGoBtn = nullptr;
}

static void resumeStartCb(lv_event_t *e) {
    int i = resumeIdx;
    closeResumeDlg();
    startVideo(i, 0.0f);
}

static void resumeGoCb(lv_event_t *e) {
    int i = resumeIdx;
    float s = (float)resumeSec;
    closeResumeDlg();
    startVideo(i, s);
}

// Tapping the dimmed area cancels. Child buttons bubble their click here,
// so the target is checked: only a click on the backdrop itself dismisses.
static void resumeDismissCb(lv_event_t *e) {
    if (lv_event_get_target(e) != resumeDlg) return;
    closeResumeDlg();
}

static void showResumeDlg(int idx, uint32_t sec) {
    if (resumeDlg) return;

    resumeIdx = idx;
    resumeSec = sec;
    Serial.printf("resume: prompt %s at %us\n", files[idx].name.c_str(), (unsigned)sec);

    char cur[16], tot[16], line[48];
    fmtTime(cur, sizeof(cur), (float)sec);
    fmtTime(tot, sizeof(tot), (float)files[idx].meta.durSec);
    snprintf(line, sizeof(line), "From %s of %s", cur, tot);

    resumeDlg = lv_obj_create(lv_layer_top());
    lv_obj_set_size(resumeDlg, SCR_W, SCR_H);
    lv_obj_set_pos(resumeDlg, 0, 0);
    lv_obj_set_style_bg_color(resumeDlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(resumeDlg, LV_OPA_60, 0);
    lv_obj_set_style_border_width(resumeDlg, 0, 0);
    lv_obj_set_style_radius(resumeDlg, 0, 0);
    lv_obj_set_style_pad_all(resumeDlg, 0, 0);
    lv_obj_clear_flag(resumeDlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(resumeDlg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(resumeDlg, resumeDismissCb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(resumeDlg);
    lv_obj_set_size(box, 300, 132);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, T_LINE, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 12, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = label(box, "Resume playback?", T_TEXT, &lv_font_montserrat_16);
    lv_obj_set_pos(t, 16, 12);

    lv_obj_t *n = label(box, files[idx].name.c_str(), T_SUB, &lv_font_montserrat_12);
    lv_obj_set_pos(n, 16, 38);
    lv_obj_set_size(n, 268, 18);
    lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);

    lv_obj_t *f = label(box, line, T_ACCENT, &lv_font_montserrat_12);
    lv_obj_set_pos(f, 16, 58);

    lv_obj_t *start = lv_btn_create(box);
    lv_obj_set_size(start, 128, 38);
    lv_obj_set_pos(start, 16, 82);
    lv_obj_set_style_bg_color(start, T_SURFACE2, 0);
    lv_obj_set_style_border_color(start, T_LINE, 0);
    lv_obj_set_style_border_width(start, 1, 0);
    lv_obj_set_style_radius(start, 8, 0);
    lv_obj_set_style_shadow_width(start, 0, 0);
    resumeStartBtn = start;
    lv_obj_add_event_cb(start, resumeStartCb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = label(start, "Start over", T_TEXT, &lv_font_montserrat_12);
    lv_obj_center(sl);

    lv_obj_t *go = lv_btn_create(box);
    lv_obj_set_size(go, 128, 38);
    lv_obj_set_pos(go, 156, 82);
    lv_obj_set_style_bg_color(go, T_ACCENT, 0);
    lv_obj_set_style_border_width(go, 0, 0);
    lv_obj_set_style_radius(go, 8, 0);
    lv_obj_set_style_shadow_width(go, 0, 0);
    resumeGoBtn = go;
    lv_obj_add_event_cb(go, resumeGoCb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *gl = label(go, "Resume", lv_color_hex(0x061018), &lv_font_montserrat_12);
    lv_obj_center(gl);
}

static void requestPlay(int idx) {
    if (idx < 0 || idx >= fileCount) return;

    if (!resumePromptOn) {
        startVideo(idx, 0.0f);
        return;
    }

    uint32_t saved = loadResume(files[idx].name);
    uint32_t dur = files[idx].meta.durSec;
    if (saved > 3 && (!dur || saved < dur - 5)) {
        showResumeDlg(idx, saved);
        return;
    }
    startVideo(idx, 0.0f);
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
    } else {
        if (n >= fileCount || n < 0) return -1;
    }
    return n;
}

static void jumpFile(int dir) {
    int n = stepIndex(dir, true);
    if (n < 0) return;
    savePosition();
    audio.flush();          // same format -> begin() keeps the driver
    startVideo(n);
}

static void seekTo(float sec) {
    if (sec < 0) sec = 0;
    if (player.duration() > 0.01f && sec > player.duration()) sec = player.duration();
    player.seekTo(sec);
    if (!player.step()) player.redraw();
    if (overlay) drawOverlay();
}

// ---------------------------------------------------------------------
//  player input
// ---------------------------------------------------------------------
static void onPress(int x, int y) {
    Serial.printf("ui: press %d,%d\n", x, y);
    touching = true;
    pressX = x;
    pressY = y;
    pressMs = millis();
    gesture = G_NONE;
    overlayAt = millis();
    // Deliberately no pause here. A single noisy touch sample used to stop
    // the decoder; now only a confirmed tap or a real drag freezes it.
}

static void onDrag(int x, int y) {
    const int dx = x - pressX;
    const int dy = y - pressY;
    overlayAt = millis();

    if (gesture == G_NONE) {
        if (abs(dx) < 16 && abs(dy) < 16) return;

        if (overlay && hit(R_SEEK, pressX, pressY)) {
            gesture = G_SEEK;
        } else if (abs(dx) > abs(dy) + 8) {
            gesture = G_SEEK;
        } else if (pressX < 112) {
            gesture = G_BRIGHT;
        } else if (pressX > 208) {
            gesture = G_VOL;
        } else {
            return;
        }

        // a real drag: hold the frame while the indicator is on screen
        resumeAfter = player.playing();
        if (resumeAfter) {
            player.pause();
            audio.flush();
        }

        if (gesture == G_BRIGHT) {
            startBrightPct = (brightness * 100) / 255;
            vsDrawCard(62, "BRIGHT", RC_ACCENT);
        } else if (gesture == G_VOL) {
            startVol = volume;
            vsDrawCard(258, "VOLUME", RC_ACCENT);
        }
    }

    if (gesture == G_BRIGHT) {
        // Relative to the value at gesture start. Adding the delta to the
        // *current* value made it compound every event and snap to 0/100.
        int pct = startBrightPct + ((pressY - y) * 100) / 170;
        if (pct < 8) pct = 8;
        if (pct > 100) pct = 100;
        int v = (pct * 255) / 100;
        if (v < 20) v = 20;
        brightness = (uint8_t)v;
        applyBrightness();
        vsDrawValue(pct);
    } else if (gesture == G_VOL) {
        int pct = startVol + ((pressY - y) * 100) / 170;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        volume = (uint8_t)pct;
        audio.setVolume(volume);
        vsDrawValue(pct);
    } else if (gesture == G_SEEK) {
        float p = (float)(x - 8) / (float)(SCR_W - 16);
        if (p < 0) p = 0;
        if (p > 1) p = 1;
        seekPreview = p * player.duration();
        if (overlay) {
            drawSeekArea(seekPreview);
        } else {
            char a[16], b[16];
            fmtTime(a, sizeof(a), seekPreview);
            fmtTime(b, sizeof(b), player.duration());
            String s = String(a) + " / " + b;
            drawPill(s.c_str());
            pillUntil = millis() + 400;
        }
    }
}

static void onRelease(int x, int y) {
    touching = false;

    const int dx = x - pressX;
    const int dy = y - pressY;
    const uint32_t held = millis() - pressMs;
    const bool wasTap = gesture == G_NONE && abs(dx) < 16 && abs(dy) < 16 && held >= 20 && held < 450;

    if (gesture == G_SEEK) {
        if (seekPreview >= 0.0f) {
            float t = seekPreview;
            seekPreview = -1.0f;
            seekTo(t);
        }
    } else if (gesture == G_BRIGHT) {
        saveSetting("bright", brightness);
    } else if (gesture == G_VOL) {
        saveSetting("vol", volume);
    }

    if (gesture != G_NONE) {
        gesture = G_NONE;
        vsClose();
        if (overlay) {
            player.redraw();
            drawOverlay();
        } else {
            player.redraw();
            if (resumeAfter) player.play();
            else             drawPausedBadge();
        }
        return;
    }

    if (!wasTap) return;

    if (!overlay) {
        // Controls appear at once. The old 340 ms tap delay made the screen
        // feel unresponsive and ate short taps.
        if (player.playing()) {
            player.pause();
            audio.flush();
        }
        resumeAfter = true;
        showOverlay();
        freshTap = true;
        return;
    }

    // A second tap inside the double-tap window is a seek - but only when it
    // lands on the video. Taps on a control must never be hijacked into a
    // seek, which is why pressing zoom right after the chrome appeared used
    // to jump 10 s instead of changing the zoom.
    if (freshTap && (millis() - lastShowMs) < 320) {
        const bool onControl =
            hit(R_PLAY, pressX, pressY) || hit(R_BACK, pressX, pressY) ||
            hit(R_LOCK_HIT, pressX, pressY) ||
            hit(R_ZOOM_HIT, pressX, pressY) || hit(R_PREV, pressX, pressY) ||
            hit(R_NEXT, pressX, pressY) || hit(R_B10, pressX, pressY) ||
            hit(R_F10, pressX, pressY) || hit(R_SEEK, pressX, pressY);

        if (!onControl) {
            freshTap = false;
            if (pressX < 106)      { seekTo(player.position() - 10); drawOverlay(); }
            else if (pressX > 214) { seekTo(player.position() + 10); drawOverlay(); }
            else                   { resumePlayback(); }
            return;
        }
    }
    freshTap = false;

    if (hit(R_PLAY, pressX, pressY)) {
        resumePlayback();
    } else if (hit(R_BACK, pressX, pressY)) {
        exitPlayer();
    } else if (hit(R_LOCK_HIT, pressX, pressY)) {
        locked = true;
        lockCardShown = false;
        resumePlayback();                 // keep watching, chrome hidden
        Serial.println("ui: locked");
    } else if (hit(R_ZOOM_HIT, pressX, pressY)) {
        cycleZoom();
        player.redraw();
        drawOverlay();
    } else if (hit(R_PREV, pressX, pressY)) {
        jumpFile(-1);
    } else if (hit(R_NEXT, pressX, pressY)) {
        jumpFile(+1);
    } else if (hit(R_B10, pressX, pressY)) {
        seekTo(player.position() - 10);
        drawOverlay();
    } else if (hit(R_F10, pressX, pressY)) {
        seekTo(player.position() + 10);
        drawOverlay();
    } else if (hit(R_SEEK, pressX, pressY)) {
        float p = (float)(pressX - 8) / (float)(SCR_W - 16);
        if (p < 0) p = 0;
        if (p > 1) p = 1;
        seekTo(p * player.duration());
        drawOverlay();
    } else {
        // Tapping the picture is play/pause: controls up means paused, so a
        // tap resumes. The auto-hide timer still hides without resuming.
        resumePlayback();
    }
}

static void handlePlayerTouch() {
    int x, y;
    bool down = readTouch(x, y);

    if (locked) {
        // First tap shows the lock card (and freezes), next tap unlocks.
        if (down && !touching) {
            touching = true;
            handleLockedTap();
        } else if (!down && touching) {
            touching = false;
        }
        return;
    }

    if (down && !touching) onPress(x, y);
    else if (down && touching) onDrag(x, y);
    else if (!down && touching) onRelease(x, y);
}

static void handlePlayerButton() {
    static bool last = HIGH;
    static uint32_t pressedAt = 0;
    bool now = digitalRead(PIN_BTN_BOOT);

    if (now == LOW && last == HIGH) {
        pressedAt = millis();
        noteActivity();
        if (screenAsleep) screenWake();
    }
    if (now == HIGH && last == LOW) {
        const uint32_t held = millis() - pressedAt;
        Serial.printf("ui: boot held=%u\n", (unsigned)held);
        if (held < 40) { last = now; return; }    // contact bounce
        if (held > 3000) { last = now; return; }  // stuck / floating pin
        if (held > 900) { exitPlayer(); return; }
        // BOOT is a play/pause toggle: chrome up means paused
        if (overlay) {
            resumePlayback();
        } else {
            resumeAfter = player.playing();
            if (resumeAfter) { player.pause(); audio.flush(); }
            showOverlay();
            Serial.println("ui: overlay (button)");
        }
    }
    last = now;
}

static void marqueeTick() {
    if (!overlay || titleW <= R_TITLE.w - 6) return;
    uint32_t now = millis();
    if ((int32_t)(now - titleNext) < 0) return;

    titleScroll += 3;
    if (titleScroll > titleW + 24) {
        titleScroll = 0;
        titleNext = now + 900;
    } else {
        titleNext = now + 90;
    }
    drawTitle();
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
    return inPlayer;
}

static void playerLoop() {
    if (!inPlayer) return;

    if (player.playing()) {
        gLoopPhase = 2;
        bool ok = player.tick();
        gLoopPhase = 1;

        if (!ok) {
            // A card I/O failure is not the end of the clip: stop, remount,
            // and rebuild the library. Treating it as EOF used to skip
            // through every file in a burst, and before the read bounds
            // were added it could freeze the whole UI.
            if (player.ioError()) {
                savePosition();                 // resume point survives whatever follows
                if (recoverPlayback()) return;
                if (inPlayer) exitPlayer();
                if (!sdReady) onCardLost();     // card is gone: hot-plug screen
                else {
                    pendingCardRecover = true;
                    showMessage("Card read error", "Reseat the card, then tap to retry");
                }
                return;
            }
            savePosition();
            int n = loopMode ? stepIndex(+1, true) : stepIndex(+1, false);
            if (n >= 0) { audio.flush(); startVideo(n); }
            else exitPlayer();
            return;
        }
    } else if (overlay && !touching &&
               millis() - overlayAt > (uint32_t)hideSec * 1000) {
        hideOverlay();
    }

    if (pillUntil && (int32_t)(millis() - pillUntil) >= 0) {
        pillUntil = 0;
        if (overlay) {
            gLoopPhase = 4;
            drawOverlay();
            gLoopPhase = 1;
        } else if (!touching) {
            gLoopPhase = 4;
            player.redraw();
            gLoopPhase = 1;
            if (resumeAfter) player.play();
        }
    }

    marqueeTick();
    gLoopPhase = 3;
    handlePlayerTouch();
    gLoopPhase = 1;
    handlePlayerButton();
}

// =====================================================================
//  audio self-test (serial "beep")
// =====================================================================
static void playChime(uint16_t ms = 150) {
    if (!audio.begin(22050, 1)) { Serial.println("chime: audio init failed"); return; }
    audio.setVolume(85);

    const float step = 2.0f * PI * 523.25f / 22050.0f;   // C5
    float ph = 0;
    int16_t buf[256];
    int blocks = (int)((22050L * ms / 1000) / 256);
    for (int b = 0; b < blocks; b++) {
        for (int i = 0; i < 256; i++) {
            float env = 1.0f;
            int at = b * 256 + i;
            int total = blocks * 256;
            if (at < 440) env = at / 440.0f;
            if (at > total - 880) env = (total - at) / 880.0f;
            if (env < 0) env = 0;
            buf[i] = (int16_t)(sinf(ph) * 20000.0f * env);
            ph += step;
            if (ph > 2.0f * PI) ph -= 2.0f * PI;
        }
        audio.writeDirect(buf, 256);
    }
    delay(700);
    audio.dumpStats();
    Serial.println("chime: done");
}

// =====================================================================
//  setup / loop
// =====================================================================
static void initDisplay() {
    ledcSetup(0, 25000, 8);
    ledcAttachPin(PIN_TFT_BL, 0);
    ledcWrite(0, brightness);

    touchSPI.begin(PIN_SPI_SCLK, PIN_SPI_MISO, PIN_SPI_MOSI, -1);
    tft.init();
    tft.setRotation(1);
    ts.begin(touchSPI);
    ts.setRotation(1);
}

static void initLvgl() {
    lv_init();

    static lv_color_t buf1[SCR_W * 10];
    static lv_color_t buf2[SCR_W * 10];
    static lv_disp_draw_buf_t drawBuf;
    lv_disp_draw_buf_init(&drawBuf, buf1, buf2, SCR_W * 10);

    static lv_disp_drv_t dispDrv;
    lv_disp_drv_init(&dispDrv);
    dispDrv.hor_res = SCR_W;
    dispDrv.ver_res = SCR_H;
    dispDrv.flush_cb = dispFlush;
    dispDrv.draw_buf = &drawBuf;
    lv_disp_drv_register(&dispDrv);

    static lv_indev_drv_t indevDrv;
    lv_indev_drv_init(&indevDrv);
    indevDrv.type = LV_INDEV_TYPE_POINTER;
    indevDrv.read_cb = touchRead;
    lv_indev_drv_register(&indevDrv);

    buildSplash();
    buildLibrary();
    buildMessage();
}

void setup() {
    Serial.setRxBufferSize(32768);  // upload bursts arrive faster than LVGL frames
    Serial.begin(921600);           // file upload over USB: 115200 was far too slow
    // Empty the 128-byte UART FIFO after 16 bytes instead of ~120: at 2 Mbaud
    // the default leaves ~40 us of slack and bytes were lost mid-upload.
    Serial.setRxFIFOFull(16);
    delay(300);
    Serial.printf("\n=== %s %s ===\n", APP_NAME, APP_VERSION);

    // Started now so a hang during boot is caught too, but disarmed until
    // the first screen is ready: scanning and thumbnails may take a while.
    xTaskCreatePinnedToCore(hangWatchdog, "wdog", 3072, nullptr, 1, nullptr, 1);

    pinMode(PIN_BTN_BOOT, INPUT_PULLUP);

    player.attachAudio(&audio);   // without this the player drops every audio chunk
    // 8 KB card blocks; 24 KB window stays under the 32 KB RX buffer.
    uplink.configure(8192, 24 * 1024, uploadUiOpen, uploadUiUpdate, uploadUiDone);

    loadSettings();
    audio.setBoost(boostOn);
    lastActivity = millis();
    initDisplay();
    initLvgl();

    lv_scr_load(scrSplash);
    for (int i = 0; i <= 30; i += 3) {
        lv_bar_set_value(splashBar, i, LV_ANIM_OFF);
        lv_timer_handler();
        delay(10);
    }

    // microSD - the module needs its CS held high and MISO pulled up
    // before the card will answer on the shared bus
    // Always build settings so tapping the gear never dereferences null widgets
    // even if no card was mounted at boot.
    if (!mountSD()) {
        Serial.println("SD mount failed - check CS 9 / MISO 16 / card format");
        buildSettings();
        refreshLibrary();
        showNoCard();               // loop() mounts it the moment one is inserted
        sdNextPoll = millis() + 1200;
        gWatchdogArmed = true;
        return;
    }

    // thumbnail cache directory (silently skipped if the card is locked)
    if (!SD.exists("/mxplayer")) SD.mkdir("/mxplayer");
    if (!SD.exists("/mxplayer/thumbs")) SD.mkdir("/mxplayer/thumbs");
    Serial.printf("thumb cache: %s\n", SD.exists("/mxplayer/thumbs") ? "ok" : "unavailable");

    lv_bar_set_value(splashBar, 40, LV_ANIM_OFF);
    lv_timer_handler();

    scanLibrary();
    Serial.printf("library: %d video(s) found\n", fileCount);

    buildThumbs();
    lv_bar_set_value(splashBar, 100, LV_ANIM_OFF);
    lv_timer_handler();
    delay(60);

    buildSettings();      // needs a mounted card for the storage line
    refreshLibrary();
    lv_scr_load(scrLibrary);

    // The UI is live from here on; anything longer than 8 s without a loop
    // pass is a hang, and a restart is better than a frozen panel.
    gWatchdogArmed = true;
}

// bench hooks - the same commands work in the library and in the player
static void dumpObj(lv_obj_t *o, int depth) {
    if (!o || depth > 4) return;
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    const char *txt = "";
    if (lv_obj_get_class(o) == &lv_label_class) txt = lv_label_get_text(o);
    Serial.printf("%*s%3dx%-3d @ %3d,%-3d %s\n", depth * 2, "",
                  (int)(a.x2 - a.x1 + 1), (int)(a.y2 - a.y1 + 1),
                  (int)a.x1, (int)a.y1, txt);
    uint32_t n = lv_obj_get_child_cnt(o);
    for (uint32_t i = 0; i < n; i++) dumpObj(lv_obj_get_child(o, i), depth + 1);
}

// ---------------------------------------------------------------------
//  serial upload: "put <size> <name>" then exactly <size> raw bytes
// ---------------------------------------------------------------------
static bool upLibDirty = false;     // a finished upload added a clip

// ---------------------------------------------------------------------
//  upload overlay: animated receiving card on the panel
// ---------------------------------------------------------------------
static lv_obj_t *upLayer = nullptr, *upCard = nullptr, *upBar = nullptr;
static lv_obj_t *upPct = nullptr, *upBytes = nullptr, *upTitle = nullptr;
static lv_obj_t *upCheck = nullptr, *upFileLbl = nullptr, *upSpinner = nullptr;
static uint32_t upHideAt = 0;
static int      upLastPct = -1;

static void upOpaExec(void *obj, int32_t v) {
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void upFadeDone(lv_anim_t *a) {
    if (upLayer) { lv_obj_del(upLayer); upLayer = nullptr; }
    upCard = upBar = upPct = upBytes = upTitle = nullptr;
    upCheck = upFileLbl = upSpinner = nullptr;
}

static void uploadUiFade(bool in) {
    if (!upLayer) return;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, upLayer);
    lv_anim_set_values(&a, in ? LV_OPA_TRANSP : LV_OPA_COVER,
                       in ? LV_OPA_COVER : LV_OPA_TRANSP);
    lv_anim_set_time(&a, in ? 220 : 340);
    lv_anim_set_exec_cb(&a, upOpaExec);
    if (!in) lv_anim_set_ready_cb(&a, upFadeDone);
    lv_anim_start(&a);
}

static void uploadUiOpen(const String &name, uint32_t total) {
    gWatchdogArmed = false;      // card writes can outlast a loop pass
    if (upLayer) {
        lv_anim_del(upLayer, upOpaExec);
        lv_obj_del(upLayer);
        upLayer = nullptr;
    }
    screenWake();
    upLastPct = -1;
    upHideAt = 0;

    upLayer = lv_obj_create(lv_layer_top());
    lv_obj_set_size(upLayer, SCR_W, SCR_H);
    lv_obj_set_pos(upLayer, 0, 0);
    lv_obj_set_style_bg_color(upLayer, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(upLayer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(upLayer, 0, 0);
    lv_obj_set_style_radius(upLayer, 0, 0);
    lv_obj_set_style_pad_all(upLayer, 0, 0);
    lv_obj_clear_flag(upLayer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(upLayer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_opa(upLayer, LV_OPA_TRANSP, 0);

    upCard = lv_obj_create(upLayer);
    lv_obj_set_size(upCard, 300, 192);
    lv_obj_center(upCard);
    lv_obj_set_style_bg_color(upCard, T_SURFACE, 0);
    lv_obj_set_style_bg_opa(upCard, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(upCard, T_LINE, 0);
    lv_obj_set_style_border_width(upCard, 1, 0);
    lv_obj_set_style_radius(upCard, 12, 0);
    lv_obj_set_style_pad_all(upCard, 0, 0);
    lv_obj_set_style_shadow_width(upCard, 0, 0);
    lv_obj_clear_flag(upCard, LV_OBJ_FLAG_SCROLLABLE);

    upSpinner = lv_spinner_create(upCard, 900, 70);
    lv_obj_set_size(upSpinner, 40, 40);
    lv_obj_align(upSpinner, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_set_style_arc_width(upSpinner, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(upSpinner, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_arc_width(upSpinner, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(upSpinner, T_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(upSpinner, LV_OPA_TRANSP, LV_PART_KNOB);

    upCheck = label(upCard, LV_SYMBOL_OK, lv_color_hex(0x34D399), &lv_font_montserrat_28);
    lv_obj_align(upCheck, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_add_flag(upCheck, LV_OBJ_FLAG_HIDDEN);

    upTitle = label(upCard, "Receiving video", T_TEXT, &lv_font_montserrat_16);
    lv_obj_align(upTitle, LV_ALIGN_TOP_MID, 0, 62);

    upFileLbl = label(upCard, name.c_str(), T_SUB, &lv_font_montserrat_12);
    lv_obj_set_size(upFileLbl, 264, 18);
    lv_label_set_long_mode(upFileLbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(upFileLbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(upFileLbl, LV_ALIGN_TOP_MID, 0, 92);

    upBar = lv_bar_create(upCard);
    lv_obj_set_size(upBar, 244, 6);
    lv_obj_align(upBar, LV_ALIGN_TOP_MID, 0, 120);
    lv_obj_set_style_bg_color(upBar, T_SURFACE2, LV_PART_MAIN);
    lv_obj_set_style_radius(upBar, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(upBar, T_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_color(upBar, lv_color_hex(0x64B5F6), LV_PART_INDICATOR);
    lv_obj_set_style_bg_grad_dir(upBar, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
    lv_obj_set_style_radius(upBar, 3, LV_PART_INDICATOR);
    lv_bar_set_range(upBar, 0, 100);

    upPct = label(upCard, "0%", T_ACCENT, &lv_font_montserrat_14);
    lv_obj_align(upPct, LV_ALIGN_TOP_MID, 0, 132);

    upBytes = label(upCard, " ", T_SUB, &lv_font_montserrat_12);
    lv_obj_align(upBytes, LV_ALIGN_TOP_MID, 0, 158);

    uploadUiFade(true);
}

static void uploadUiUpdate(uint32_t got, uint32_t total, uint32_t bps) {
    if (!upLayer || !upBar || !total) return;
    int pct = (int)((uint64_t)got * 100 / total);
    upLastPct = pct;
    noteActivity();
    lv_bar_set_value(upBar, pct, LV_ANIM_ON);
    if (bps > 0 && got < total) {
        uint32_t eta = (total - got) / bps;
        lv_label_set_text_fmt(upPct, "%d%%  -  %u:%02u left", pct, (unsigned)(eta / 60), (unsigned)(eta % 60));
    } else {
        lv_label_set_text_fmt(upPct, "%d%%", pct);
    }
    char tb[48];    // libc snprintf: LVGL's formatter has no %f
    snprintf(tb, sizeof(tb), "%.1f / %.1f MB   %u KB/s",
             got / 1048576.0f, total / 1048576.0f, (unsigned)(bps / 1024));
    lv_label_set_text(upBytes, tb);
    lv_obj_align(upBytes, LV_ALIGN_TOP_MID, 0, 158);
    lv_obj_align(upPct, LV_ALIGN_TOP_MID, 0, 132);
}

// One new clip: probe + thumbnail it instead of rescanning the card. A
// full rescan stalled the next "put" of a batch past the browser timeout.
static void libraryAddFile(const String &name, uint32_t size) {
    int slot = -1;
    for (int i = 0; i < fileCount; i++) if (files[i].name == name) { slot = i; break; }
    if (slot < 0) {
        if (fileCount >= MAX_FILES) return;
        slot = fileCount++;
    }
    Entry &e = files[slot];
    if (e.thumb) { free(e.thumb); e.thumb = nullptr; }
    memset(&e.dsc, 0, sizeof(lv_img_dsc_t));
    e.name = name;
    e.size = size;
    e.meta = AviMeta();
    File f = SD.open(("/" + name).c_str(), FILE_READ);
    if (f) {
        e.mtime = (uint32_t)f.getLastWrite();
        AviThumb::probe(f, e.meta);
        f.close();
    }
    AviThumb::removeCache(name.c_str());
    sortEntries();
}

static void uploadUiDone(bool ok, const char *msg, const String &name, uint32_t size) {
    gWatchdogArmed = true;
    if (ok) {
        libraryAddFile(name, size);
        sdFreeB = sdFreeB > size ? sdFreeB - size : 0;
        upLibDirty = true;
    }
    if (!upLayer) return;
    if (upSpinner) lv_obj_add_flag(upSpinner, LV_OBJ_FLAG_HIDDEN);
    if (ok) {
        if (upCheck) lv_obj_clear_flag(upCheck, LV_OBJ_FLAG_HIDDEN);
        if (upTitle) {
            lv_label_set_text(upTitle, "Saved to card");
            lv_obj_set_style_text_color(upTitle, lv_color_hex(0x34D399), 0);
        }
        if (upBar) lv_bar_set_value(upBar, 100, LV_ANIM_ON);
        if (upPct) lv_label_set_text(upPct, "100%");
        if (upBytes) lv_label_set_text(upBytes, "Video is on the card");
        upHideAt = millis() + 900;
    } else {
        if (upCheck) lv_obj_add_flag(upCheck, LV_OBJ_FLAG_HIDDEN);
        if (upTitle) {
            lv_label_set_text(upTitle, "Upload failed");
            lv_obj_set_style_text_color(upTitle, T_DANGER, 0);
        }
        if (upBar) lv_obj_set_style_bg_color(upBar, T_DANGER, LV_PART_INDICATOR);
        if (upPct) lv_label_set_text(upPct, "!");
        if (upBytes) lv_label_set_text(upBytes, msg ? msg : "Try again");
        upHideAt = millis() + 1800;
    }
}

static void beginUpload(uint32_t size, uint32_t crc, String name) {
    if (!sdReady) { Serial.println("ERR nocard"); return; }
    if (inPlayer) exitPlayer();             // the browser asked: stop and receive
    uplink.start(size, crc, name, sdFreeB);
}

static void handleCommand(const String &cmd) {
    if (uplink.handleCommand(cmd)) return;   // baud / ping
    if (cmd == "ui") {
        for (int i = 0; i < 4; i++) {
            switchTab(i);
            lv_refr_now(NULL);
            Serial.printf("--- tab %d ---\n", i);
            dumpObj(settingsPages[i], 0);
        }
        switchTab(settingsTab);
        return;
    } else if (cmd == "settings") {
        openSettingsCb(NULL);
        Serial.println("screen: settings");
        return;
    } else if (cmd == "library") {
        lv_scr_load(scrLibrary);
        lv_obj_invalidate(lv_scr_act());
        lv_refr_now(NULL);
        Serial.println("screen: library");
        return;
    } else if (cmd.startsWith("tap ") && inPlayer) {
        int sp = cmd.indexOf(' ', 4);
        int x = cmd.substring(4, sp).toInt();
        int y = cmd.substring(sp + 1).toInt();
        onPress(x, y);
        delay(60);
        onRelease(x, y);
        Serial.printf("tap %d,%d injected\n", x, y);
    } else if (cmd.startsWith("drag ") && inPlayer) {
        int a = 0, b = 0, c = 0, d = 0;
        if (sscanf(cmd.c_str(), "drag %d %d %d %d", &a, &b, &c, &d) == 4) {
            onPress(a, b);
            for (int i = 1; i <= 6; i++)
                onDrag(a + (c - a) * i / 6, b + (d - b) * i / 6);
            onRelease(c, d);
            Serial.printf("drag %d,%d to %d,%d -> vol=%u bright=%u\n",
                          a, b, c, d, volume, brightness);
        }
    } else if (cmd.startsWith("hide ")) {
        int v = cmd.substring(5).toInt();
        setHideChoice(v == 5 ? 0 : v == 20 ? 2 : 1);
        Serial.printf("hideSec=%u\n", hideSec);
    } else if (cmd == "files") {
        for (int i = 0; i < fileCount; i++)
            Serial.printf("%d: %-40s %8u  t=%u\n", i, files[i].name.c_str(),
                          (unsigned)files[i].size, (unsigned)files[i].mtime);
    } else if (cmd == "info") {
        Serial.printf("INFO %s %u %s %u\n",
                      ESP.getChipModel(),
                      (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                      APP_VERSION,
                      (unsigned)(sdReady ? SD.cardSize() / (1024ULL * 1024ULL) : 0));
    } else if (cmd == "ls") {
        uint32_t cardMB = sdReady ? (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL)) : 0;
        uint32_t freeMB = (uint32_t)(sdFreeB / (1024ULL * 1024ULL));
        Serial.printf("LS %d %u %u\n", fileCount, (unsigned)cardMB, (unsigned)freeMB);
        for (int i = 0; i < fileCount; i++)
            Serial.printf("F\t%d\t%u\t%s\n", i, (unsigned)files[i].size, files[i].name.c_str());
        Serial.println("END");
    } else if (cmd.startsWith("rm ")) {
        int i = cmd.substring(3).toInt();
        if (inPlayer && i == currentIndex) exitPlayer();   // never delete an open file
        bool ok = deleteFileAt(i);
        refreshLibrary();
        Serial.printf("OK rm %d %d\n", i, ok ? 1 : 0);
    } else if (cmd.startsWith("put ")) {
        int sp1 = cmd.indexOf(' ', 4);
        int sp2 = sp1 > 0 ? cmd.indexOf(' ', sp1 + 1) : -1;
        if (sp2 < 0) {
            Serial.println("ERR put");
        } else {
            uint32_t size = (uint32_t)cmd.substring(4, sp1).toInt();
            uint32_t crc = (uint32_t)strtoul(cmd.substring(sp1 + 1, sp2).c_str(), nullptr, 10);
            beginUpload(size, crc, cmd.substring(sp2 + 1));
        }
    } else if (cmd == "resume" || cmd.startsWith("resume ")) {
        if (resumeDlg && cmd.startsWith("resume ")) {
            int k = cmd.substring(7).toInt();
            if (k == 0 && resumeStartBtn) {
                lv_event_send(resumeStartBtn, LV_EVENT_CLICKED, NULL);
                Serial.println("resume: start over clicked");
            } else if (k == 1 && resumeGoBtn) {
                lv_event_send(resumeGoBtn, LV_EVENT_CLICKED, NULL);
                Serial.println("resume: resume clicked");
            } else if (k == 2) {
                lv_event_send(resumeDlg, LV_EVENT_CLICKED, NULL);
                Serial.printf("resume: backdrop clicked -> open=%d\n", (int)(resumeDlg != nullptr));
            }
        } else {
            if (cmd.indexOf(' ') > 0) {
                resumePromptOn = cmd.endsWith("on");
                saveFlag("rprompt", resumePromptOn);
                if (resumeSw) {
                    if (resumePromptOn) lv_obj_add_state(resumeSw, LV_STATE_CHECKED);
                    else lv_obj_clear_state(resumeSw, LV_STATE_CHECKED);
                }
            }
            Serial.printf("resume prompt: %s\n", resumePromptOn ? "on" : "off");
        }
    } else if (cmd.startsWith("get ")) {
        int i = cmd.substring(4).toInt();
        if (i < 0 || i >= fileCount) {
            Serial.println("ERR get");
        } else {
            File f = SD.open(("/" + files[i].name).c_str(), FILE_READ);
            if (!f) {
                Serial.println("ERR get");
            } else {
                Serial.printf("GET %u %s\n", (unsigned)f.size(), files[i].name.c_str());
                Serial.flush();
                uint8_t gbuf[1024];
                while (f.available()) {
                    size_t n = f.read(gbuf, sizeof(gbuf));
                    if (!n) break;
                    Serial.write(gbuf, n);
                }
                f.close();
                Serial.flush();
                Serial.println();
            }
        }
    } else if (cmd == "sort") {
        sortCb(NULL);
    } else if (cmd == "sleepnow") {
        screenSleepNow();
        Serial.printf("asleep=%d\n", (int)screenAsleep);
    } else if (cmd == "idletest") {
        lastActivity = millis() - (uint32_t)sleepMin * 60000UL - 1000;
        idleCheck();
        Serial.printf("idle: sleepMin=%u asleep=%d\n", sleepMin, (int)screenAsleep);
    } else if (cmd == "wake") {
        screenWake();
        Serial.printf("asleep=%d\n", (int)screenAsleep);
    } else if (cmd == "locktap" && inPlayer) {
        handleLockedTap();
        Serial.printf("locktap -> locked=%d card=%d\n", (int)locked, (int)lockCardShown);
    } else if (cmd == "lock" && inPlayer) {
        locked = true;
        lockCardShown = false;
        resumePlayback();
        Serial.println("ui: locked");
    } else if (cmd == "sd") {
        bool ok = recoverCard();
        Serial.printf("sd: remount %s at %u kHz, %d files\n",
                      ok ? "ok" : "failed", (unsigned)(sdMountedHz / 1000), fileCount);
    } else if (cmd.startsWith("rowclick ") && !inPlayer) {
        int i = cmd.substring(9).toInt();
        lv_obj_t *row = lv_obj_get_child(listBox, i);
        if (row) lv_event_send(row, LV_EVENT_CLICKED, NULL);
        Serial.printf("rowclick %d -> inPlayer=%d dlg=%d\n", i, (int)inPlayer, (int)(dlgLayer != nullptr));
    } else if (cmd.startsWith("del ") && !inPlayer) {
        showDeleteDlg(cmd.substring(4).toInt());
        Serial.println("dialog: open");
    } else if (cmd == "dlg") {
        dumpObj(lv_layer_top(), 0);
    } else if (cmd == "dlgclose") {
        closeDlg();
        Serial.println("dialog: closed");
    } else if (cmd == "stall") {
        // watchdog self-test: block the loop long enough to trip it
        Serial.println("stall: blocking the loop for 12 s");
        delay(12000);
        Serial.println("stall: done (watchdog did not fire)");
    } else if (cmd == "stats") {
        audio.dumpStats();
        Serial.printf("player: %s pos=%.1f dur=%.1f fps=%.1f zoom=%.2f overlay=%d sort=%u asleep=%d btn=%d locked=%d card=%d\n",
                      player.isOpen() ? "open" : "closed",
                      player.position(), player.duration(), player.measuredFps(),
                      player.zoom(), (int)overlay, (unsigned)sortMode, (int)screenAsleep, digitalRead(PIN_BTN_BOOT), (int)locked, (int)lockCardShown);
        Serial.printf("sd: %u kHz ioerr=%d beat=%lu phase=%u\n",
                      (unsigned)(sdMountedHz / 1000), (int)player.ioError(),
                      (unsigned long)gLoopBeat, (unsigned)gLoopPhase);
        Serial.printf("heap: %u  psram: %u\n",
                      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
        Serial.printf("touch: polls=%u maxgap=%ums\n",
                      (unsigned)touchPolls, (unsigned)touchMaxGap);
        touchPolls = 0;
        touchMaxGap = 0;
    } else if (cmd == "beep" && !inPlayer) {
        playChime(300);
    } else if (cmd == "thumb" && fileCount > 0) {
        if (!files[0].thumb) { Serial.println("thumb: none"); return; }
        Serial.printf("thumb: %s  %dx%d\n", files[0].name.c_str(), THUMB_W, THUMB_H);
        for (int i = 0; i < 6; i++) Serial.printf("%04x ", (unsigned)files[0].thumb[i]);
        Serial.println();
        for (int i = 0; i < 6; i++) Serial.printf("%04x ", (unsigned)files[0].thumb[30 * THUMB_W + i]);
        Serial.println();
    } else if (cmd == "quit" && inPlayer) {
        exitPlayer();
        Serial.println("quit -> library");
    } else if (cmd.startsWith("play") && !inPlayer) {
        int n = 0;
        int sp = cmd.indexOf(' ');
        if (sp > 0) n = cmd.substring(sp + 1).toInt();
        startVideo(n);
    } else if (cmd.startsWith("seek ") && inPlayer) {
        seekTo(cmd.substring(5).toFloat());
        Serial.printf("seek -> %.1f\n", player.position());
    } else {
        Serial.println("commands: play [n], quit, seek <sec>, stats, beep");
    }
}

static void pollSerial() {
    static String cmd;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n' || c == '\r') {
            cmd.trim();
            if (cmd.length()) handleCommand(cmd);
            cmd = "";
        } else if (cmd.length() < 160) {
            cmd += c;
        }
    }
}

// ---------------------------------------------------------------------
//  SD hot-plug: the module has no card-detect pin, so the slot is probed.
//  Mounted: one raw sector read every 1.5 s (two misses = removed).
//  Empty:   a quiet single-rate mount attempt every 1.2 s.
//  Skipped while playing or uploading; those paths report I/O errors.
// ---------------------------------------------------------------------
static uint8_t  sdMiss = 0;

static void onCardMounted() {
    gWatchdogArmed = false;
    screenWake();
    noteActivity();
    if (!SD.exists("/mxplayer")) SD.mkdir("/mxplayer");
    if (!SD.exists("/mxplayer/thumbs")) SD.mkdir("/mxplayer/thumbs");
    scanLibrary();
    buildThumbs();
    refreshLibrary();
    lv_scr_load(scrLibrary);
    Serial.printf("sd: card ready, %d video(s)\n", fileCount);
    Serial.printf("CARD 1 %d\n", fileCount);   // unsolicited: the browser refreshes its list
    gWatchdogArmed = true;
}

static void onCardLost() {
    Serial.println("sd: card removed");
    closeDlg();
    closeResumeDlg();
    SD.end();
    sdReady = false;
    sdMountedHz = 0;
    sdTotalB = sdFreeB = 0;
    for (int i = 0; i < fileCount; i++) {
        if (files[i].thumb) { free(files[i].thumb); files[i].thumb = nullptr; }
    }
    fileCount = 0;
    currentIndex = -1;
    refreshLibrary();
    Serial.println("CARD 0");                   // unsolicited: the browser greys its list
    showNoCard();
}

static void cardWatch() {
    if (inPlayer || uplink.active() || upLayer) return;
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

void loop() {
    gLoopBeat++;
    gLoopPhase = 7;
    if (uplink.active()) uplink.service();
    else pollSerial();
    uplink.tick();

    if (upHideAt && (int32_t)(millis() - upHideAt) >= 0 && !uplink.active()) {
        upHideAt = 0;
        if (upLibDirty && !inPlayer) {
            upLibDirty = false;
            buildThumbs();          // only the new clip has no thumbnail yet
            refreshLibrary();
        }
        uploadUiFade(false);
    }

    idleCheck();
    cardWatch();

    if (inPlayer) {
        playerLoop();
        return;
    }

    gLoopPhase = 6;
    if (pendingCardRecover) {
        pendingCardRecover = false;
        gLoopPhase = 5;
        bool back = recoverCard();
        gLoopPhase = 6;
        if (back) lv_scr_load(scrLibrary);
        else showNoCard();          // hot-plug takes it from here
    }
    lv_timer_handler();
    gLoopPhase = 1;
    delay(2);
}
