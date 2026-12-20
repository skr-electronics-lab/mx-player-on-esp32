// MX Player on ESP32 - 1.8" ST7735 160x128 mini build.
// Same player core (AviPlayer / AudioOut / AviThumb) and MX theme as the
// 2.8" touch build; the UI is the same layout at half metrics and is
// driven by an encoder + 2 buttons (or 3 buttons).
#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <esp_heap_caps.h>
#include <vector>

#include <lvgl.h>
#include "app_config.h"
#include "theme.h"
#include "AviPlayer.h"
#include "AudioOut.h"
#include "AviThumb.h"

#if defined(BOARD_MINI_ST7735)
TFT_eSPI tft = TFT_eSPI();
static AviPlayer player(&tft);
static AudioOut  audio;

// ---------------- metrics (half of the 320x240 layout) ----------------
static const int HEAD_H2 = 18;
static const int ROW_H2  = 30;
static const int TH_W2   = 40;
static const int TH_H2   = 28;
static const int FOOT_H2 = 14;

// ---------------- input ----------------
enum Ev { EV_NONE, EV_UP, EV_DOWN, EV_SELECT, EV_BACK, EV_PLAY };
static int  g_sel = 0;
static int  g_top = 0;
static bool g_encoder = false;

struct Encoder {
    uint8_t prev = 0;
    int8_t  acc  = 0;
    uint8_t pinA = 0, pinB = 0;
    bool    init = false;
};
static Encoder enc;

static void encoderInit() {
    enc.pinA = PIN_ENC_A; enc.pinB = PIN_ENC_B;
    pinMode(enc.pinA, INPUT_PULLUP);
    pinMode(enc.pinB, INPUT_PULLUP);
    enc.prev = (digitalRead(enc.pinA) << 1) | digitalRead(enc.pinB);
    enc.init = true;
}

// returns -1, 0 or +1 detent
static int8_t encoderStep() {
    static const int8_t T[16] = {0,-1,1,0, 1,0,0,-1, -1,0,0,1, 0,1,-1,0};
    uint8_t cur = (digitalRead(enc.pinA) << 1) | digitalRead(enc.pinB);
    if (cur == enc.prev) return 0;
    enc.acc += T[(enc.prev << 2) | cur];
    enc.prev = cur;
    if (enc.acc >= 4) { enc.acc = 0; return 1; }
    if (enc.acc <= -4) { enc.acc = 0; return -1; }
    return 0;
}

struct Btn {
    uint8_t pin; bool last; uint32_t at;
};
static Btn bBack{PIN_BTN_BACK, false, 0}, bPlay{PIN_BTN_PLAY, false, 0};
static Btn bUp{PIN_BTN_UP, false, 0}, bDown{PIN_BTN_DOWN, false, 0}, bSel{PIN_BTN_SEL, false, 0};

static bool btnPressed(Btn &b, bool edge = true) {
    bool now = digitalRead(b.pin) == LOW;
    uint32_t ms = millis();
    if (now != b.last && ms - b.at > 25) {
        b.at = ms;
        b.last = now;
        if (now && edge) return true;
    }
    return false;
}

// EC11 module (GND, +, SW, DT, CLK):
//   +  -> 3V3, GND -> GND, CLK -> PIN_ENC_A, DT -> PIN_ENC_B, SW -> PIN_ENC_SW.
// With MINI_ENCODER_ONLY there are no extra buttons: a short press is
// Select, a press held >= 600 ms is Back/Menu.
static uint8_t  swLast = 1;
static uint32_t swAt = 0, swDownAt = 0;

static void inputInit() {
#ifdef MINI_INPUT_ENCODER
    g_encoder = true;
    encoderInit();
    pinMode(PIN_ENC_SW, INPUT_PULLUP);
    swLast = digitalRead(PIN_ENC_SW);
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

// short press -> EV_SELECT, hold >= 600 ms -> EV_BACK
static Ev pollEncoderSwitch() {
    uint8_t raw = digitalRead(PIN_ENC_SW);
    uint32_t ms = millis();
    if (raw == swLast || ms - swAt < 25) return EV_NONE;
    swAt = ms;
    swLast = raw;
    if (raw == LOW) { swDownAt = ms; return EV_NONE; }
    return (ms - swDownAt >= 600) ? EV_BACK : EV_SELECT;
}

static Ev readEvent() {
    if (g_encoder) {
        int8_t s = encoderStep();
        if (s > 0) return EV_DOWN;
        if (s < 0) return EV_UP;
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

// ---------------- library ----------------
struct Clip {
    String name;
    uint32_t dur = 0;
    uint32_t size = 0;
};
static std::vector<Clip> clips;
static int g_vol = 80;
static float g_seekBack = 0;

enum Mode { M_SPLASH, M_LIBRARY, M_SETTINGS, M_PLAYER };
static Mode g_mode = M_SPLASH;

// ---------------- LVGL ----------------
static void dispFlush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *px) {
    uint32_t w = area->x2 - area->x1 + 1;
    uint32_t h = area->y2 - area->y1 + 1;
    tft.startWrite();
    tft.setAddrWindow(area->x1, area->y1, w, h);
    tft.pushColors((uint16_t *)&px->full, w * h, false);
    tft.endWrite();
    lv_disp_flush_ready(drv);
}

static lv_obj_t *mkLabel(lv_obj_t *parent, const char *txt, uint32_t col, const lv_font_t *font, int x, int y) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void styleRow(lv_obj_t *row, bool on) {
    lv_obj_set_style_bg_color(row, on ? lv_color_hex(MX_SURFACE2) : lv_color_hex(MX_SURFACE), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(MX_ACCENT), 0);
    lv_obj_set_style_border_width(row, on ? 2 : 0, 0);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
}

static void drawHeader(const char *right) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(MX_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, SCR_W, HEAD_H2);
    lv_obj_set_style_bg_color(bar, lv_color_hex(MX_SURFACE), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    mkLabel(bar, "MX Player", MX_ACCENT, &lv_font_montserrat_12, 6, 3);
    lv_obj_t *r = mkLabel(bar, right ? right : "", MX_SUB, &lv_font_montserrat_12, 0, 3);
    lv_obj_align(r, LV_ALIGN_TOP_RIGHT, -6, 0);
}

static void buildLibrary() {
    g_mode = M_LIBRARY;
    lv_obj_clean(lv_scr_act());
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%u", (unsigned)clips.size());
    drawHeader(cnt);
    if (clips.empty()) {
        mkLabel(lv_scr_act(), "No AVI files", MX_TEXT, &lv_font_montserrat_14, 26, 48);
        mkLabel(lv_scr_act(), "Copy .avi to the card", MX_SUB, &lv_font_montserrat_12, 16, 66);
        return;
    }
    const int rows = (SCR_H - HEAD_H2 - FOOT_H2) / ROW_H2;   // 3
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + rows) g_top = g_sel - rows + 1;

    for (int i = 0; i < rows && g_top + i < (int)clips.size(); i++) {
        int idx = g_top + i;
        lv_obj_t *row = lv_obj_create(lv_scr_act());
        lv_obj_set_pos(row, 4, HEAD_H2 + 2 + i * ROW_H2);
        lv_obj_set_size(row, SCR_W - 8, ROW_H2 - 2);
        styleRow(row, idx == g_sel);

        // thumbnail tile box
        lv_obj_t *th = lv_obj_create(row);
        lv_obj_set_pos(th, 3, 2);
        lv_obj_set_size(th, TH_W2, TH_H2 - 4);
        lv_obj_set_style_bg_color(th, lv_color_hex(MX_BG), 0);
        lv_obj_set_style_bg_opa(th, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(th, 0, 0);
        lv_obj_set_style_radius(th, 2, 0);
        lv_obj_set_style_pad_all(th, 0, 0);
        lv_obj_clear_flag(th, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(th, LV_OBJ_FLAG_CLICKABLE);

        const char *nm = clips[idx].name.c_str();
        lv_obj_t *n = mkLabel(row, nm, MX_TEXT, &lv_font_montserrat_12, TH_W2 + 8, 3);
        lv_obj_set_width(n, SCR_W - 8 - TH_W2 - 8 - 34);
        lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);

        char dur[12];
        uint32_t s = clips[idx].dur;
        snprintf(dur, sizeof(dur), "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
        mkLabel(row, dur, MX_SUB, &lv_font_montserrat_12, SCR_W - 8 - 32, 6);
    }
    lv_obj_t *foot = mkLabel(lv_scr_act(), g_encoder ? "Turn: move  Press: play  Hold: settings"
                                                     : "Up/Down: move   Select: play", MX_SUB, &lv_font_montserrat_12, 6, SCR_H - FOOT_H2);
    lv_obj_set_style_text_font(foot, &lv_font_montserrat_12, 0);
}

static void buildSettings() {
    g_mode = M_SETTINGS;
    lv_obj_clean(lv_scr_act());
    drawHeader("Settings");
    lv_obj_t *row = lv_obj_create(lv_scr_act());
    lv_obj_set_pos(row, 4, HEAD_H2 + 4);
    lv_obj_set_size(row, SCR_W - 8, ROW_H2 - 2);
    styleRow(row, true);
    mkLabel(row, "Volume", MX_TEXT, &lv_font_montserrat_12, 8, 5);
    char v[8];
    snprintf(v, sizeof(v), "%d%%", g_vol);
    lv_obj_t *vl = mkLabel(row, v, MX_ACCENT, &lv_font_montserrat_12, SCR_W - 46, 5);
    (void)vl;
    mkLabel(lv_scr_act(), g_encoder ? "Turn: volume   Press: back" : "Up/Down: volume   Select: back",
            MX_SUB, &lv_font_montserrat_12, 6, SCR_H - FOOT_H2);}

// ---------------- player ----------------
static void drawPlayerOverlay(bool paused) {
    tft.fillRect(0, SCR_H - 16, SCR_W, 16, RC_BG);
    char t[24];
    float pos = player.position(), dur = player.duration();
    int m1 = (int)(pos / 60), s1 = (int)pos % 60;
    int m2 = (int)(dur / 60), s2 = (int)dur % 60;
    snprintf(t, sizeof(t), "%d:%02d / %d:%02d", m1, s1, m2, s2);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(RC_SUB, RC_BG);
    tft.drawString(t, 4, SCR_H - 8, 1);
    if (paused) {
        tft.fillRoundRect(SCR_W / 2 - 18, SCR_H / 2 - 12, 36, 24, 5, RC_PANEL);
        tft.drawRoundRect(SCR_W / 2 - 18, SCR_H / 2 - 12, 36, 24, 5, RC_LINE);
        tft.fillRect(SCR_W / 2 - 6, SCR_H / 2 - 6, 4, 12, RC_TEXT);
        tft.fillRect(SCR_W / 2 + 2, SCR_H / 2 - 6, 4, 12, RC_TEXT);
    }
    // progress line
    int x = 4 + (int)((SCR_W - 8) * (dur > 0.1f ? pos / dur : 0));
    tft.drawFastHLine(4, SCR_H - 17, SCR_W - 8, RC_TRACK);
    tft.drawFastHLine(4, SCR_H - 17, x - 4, RC_ACCENT);
}

static void startPlayer(int idx) {
    const char *path = clips[idx].name.c_str();
    if (!player.open(path)) {
        const char *err = player.error();
        Serial.printf("play fail: %s -> %s\n", path, err);
        lv_obj_clean(lv_scr_act());
        drawHeader("Error");
        const char *msg = strcmp(err, "unsupported frame size") == 0
                              ? "Needs 160x128 AVI"
                              : err;
        mkLabel(lv_scr_act(), msg, MX_DANGER, &lv_font_montserrat_12, 6, 40);
        g_mode = M_LIBRARY;
        return;
    }
    if (!audio.begin(player.audioRate() ? player.audioRate() : 22050, 1)) {
        Serial.println("audio init failed");
    }
    audio.setVolume((uint8_t)g_vol);
    player.setLoop(false);
    player.play();
    g_mode = M_PLAYER;
    lv_obj_clean(lv_scr_act());
    tft.fillScreen(RC_BG);
    player.tick();
}

static void exitPlayer() {
    player.close();
    audio.end();
    g_seekBack = 0;
    buildLibrary();
    lv_refr_now(nullptr);
}

static void playerLoop() {
    bool paused = !player.playing();
    if (player.playing()) {
        bool ok = player.tick();
        if (!ok && !player.isOpen()) { exitPlayer(); return; }
        if (!ok) { exitPlayer(); return; }
    }
    Ev e = readEvent();
    if (e == EV_BACK) { exitPlayer(); return; }
    if (e == EV_SELECT || e == EV_PLAY) {
        player.toggle();
        paused = !player.playing();
        if (paused) drawPlayerOverlay(true);
        else player.redraw();
        return;
    }
    if (e == EV_UP || e == EV_DOWN) {
        float step = (e == EV_UP) ? 5.0f : -5.0f;
        float nt = player.position() + step;
        if (nt < 0) nt = 0;
        if (nt > player.duration()) nt = player.duration() - 0.1f;
        player.seekTo(nt);
        if (paused) drawPlayerOverlay(true);
        return;
    }
}

// ---------------- scan ----------------
static void scanCard() {
    clips.clear();
    File root = SD.open("/");
    if (!root) return;
    File f = root.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            String n = f.name();
            if (n.length() > 4) {
                String low = n; low.toLowerCase();
                if (low.endsWith(".avi")) {
                    Clip c;
                    c.name = n;
                    if (c.name.startsWith("/")) c.name = c.name.substring(1);
                    c.size = f.size();
                    AviMeta m;
                    File &rf = f;
                    if (AviThumb::probe(rf, m)) c.dur = m.durSec;
                    clips.push_back(c);
                }
            }
        }
        f = root.openNextFile();
    }
    root.close();
}

// ---------------- serial link (Card panel) ----------------
static String g_serLine;

static void handleSerialLine(String line) {
    line.trim();
    if (!line.length()) return;
    uint32_t cardMB = SD.cardSize() ? (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL)) : 0;
    if (line == "info") {
        Serial.printf("INFO %s %u %s %u\n", ESP.getChipModel(),
                      (unsigned)(ESP.getFlashChipSize() / (1024 * 1024)),
                      APP_VERSION, (unsigned)cardMB);
    } else if (line == "ls") {
        uint64_t total = SD.totalBytes();
        uint64_t used = SD.usedBytes();
        uint32_t freeMB = (uint32_t)((total > used ? total - used : 0) / (1024ULL * 1024ULL));
        Serial.printf("LS %d %u %u\n", (int)clips.size(), (unsigned)cardMB, (unsigned)freeMB);
        for (int i = 0; i < (int)clips.size(); i++)
            Serial.printf("F\t%d\t%u\t%s\n", i, (unsigned)clips[i].size, clips[i].name.c_str());
        Serial.println("END");
    } else if (line == "refresh") {
        scanCard();
        Serial.println("OK refresh");
    } else if (line.startsWith("rm ")) {
        int i = line.substring(3).toInt();
        bool ok = false;
        if (i >= 0 && i < (int)clips.size()) {
            ok = SD.remove("/" + clips[i].name);
            scanCard();
        }
        Serial.printf("OK rm %d %d\n", i, ok ? 1 : 0);
    }
}

static void pollSerial() {
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n' || c == '\r') {
            if (g_serLine.length()) { handleSerialLine(g_serLine); g_serLine = ""; }
        } else if (g_serLine.length() < 96) {
            g_serLine += c;
        }
    }
}

// ---------------- setup / loop ----------------
static void initDisplay() {
    // Backlight is a plain GPIO on the mini module (LED pin); it is off at
    // reset, so the panel stays dark no matter what is drawn unless we
    // drive it. Turn it on after the controller is initialised.
    pinMode(PIN_TFT_BL, OUTPUT);
    digitalWrite(PIN_TFT_BL, LOW);
    tft.init();
    tft.setRotation(1);
    tft.fillScreen(RC_BG);
    digitalWrite(PIN_TFT_BL, HIGH);
}

static void initLvgl() {
    lv_init();
    static lv_color_t buf1[SCR_W * 16];
    static lv_disp_draw_buf_t drawBuf;
    lv_disp_draw_buf_init(&drawBuf, buf1, nullptr, SCR_W * 16);
    static lv_disp_drv_t dispDrv;
    lv_disp_drv_init(&dispDrv);
    dispDrv.hor_res = SCR_W;
    dispDrv.ver_res = SCR_H;
    dispDrv.flush_cb = dispFlush;
    dispDrv.draw_buf = &drawBuf;
    lv_disp_drv_register(&dispDrv);
}

void setup() {
    Serial.begin(921600);
    delay(150);
    Serial.printf("\n=== %s %s (mini) ===\n", APP_NAME, APP_VERSION);

    initDisplay();
    inputInit();

    if (!SD.begin(PIN_SD_CS, SPI, SD_SPI_HZ)) {
        Serial.println("SD mount failed");
    }
    scanCard();
    Serial.printf("clips: %u\n", (unsigned)clips.size());
    initLvgl();
    buildLibrary();
    lv_refr_now(nullptr);
}

void loop() {
    pollSerial();
    if (g_mode == M_PLAYER) {
        playerLoop();
        return;
    }
    lv_timer_handler();
    Ev e = readEvent();
    if (g_mode == M_LIBRARY) {
        if (e == EV_UP && g_sel > 0) { g_sel--; buildLibrary(); }
        else if (e == EV_DOWN && g_sel < (int)clips.size() - 1) { g_sel++; buildLibrary(); }
        else if ((e == EV_SELECT || e == EV_PLAY) && !clips.empty()) startPlayer(g_sel);
        else if (e == EV_BACK) buildSettings();
    } else if (g_mode == M_SETTINGS) {
        if (e == EV_UP || e == EV_DOWN) {
            g_vol += (e == EV_UP) ? 10 : -10;
            if (g_vol > 100) g_vol = 100;
            if (g_vol < 0) g_vol = 0;
            buildSettings();
        } else if (e == EV_SELECT || e == EV_BACK) {
            buildLibrary();
        }
    }
    delay(5);
}

#endif // BOARD_MINI_ST7735
