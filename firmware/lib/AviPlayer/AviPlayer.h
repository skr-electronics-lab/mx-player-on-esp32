#pragma once
#include <Arduino.h>
#include <FS.h>
#include <TFT_eSPI.h>
#include <JPEGDEC.h>

class AudioOut;

// =====================================================================
//  AviPlayer - streams MJPEG + PCM out of a standard .avi file
//
//  Why AVI: ffmpeg can produce it with one command, it needs no custom
//  converter tool, and standard media players can still open the file.
//
//  Video : MJPEG  (00dc / 00db chunks)
//  Audio : PCM signed 16-bit little endian (01wb chunks)
//
//  The player decodes one frame ahead, paces video against the wall
//  clock, and lets AudioOut's background task drain PCM into I2S, so a
//  slow frame never stalls the sound.
// =====================================================================
class AviPlayer {
public:
    explicit AviPlayer(TFT_eSPI *tft) : _tft(tft) {}

    bool open(const char *path);
    void close();
    bool isOpen() const { return _open; }
    void attachAudio(AudioOut *a) { _audio = a; }

    // ---- stream info ----
    uint16_t width()  const { return _info.width; }
    uint16_t height() const { return _info.height; }
    float    fps()    const { return _info.fps; }
    uint32_t frames() const { return _frameCount; }
    float    duration() const { return _duration; }
    uint32_t audioRate() const { return _info.audioRate; }
    uint8_t  audioChannels() const { return _info.audioChannels; }

    // ---- transport ----
    void play()   { _playing = true; }
    void pause()  { _playing = false; }
    void toggle() { _playing = !_playing; }
    bool playing() const { return _playing; }
    void setLoop(bool l) { _loop = l; }
    bool loop() const { return _loop; }
    void seekTo(float seconds);

    // Decode + draw the next frame when it is due. False = finished.
    bool tick();

    // Decode exactly one frame now, even while paused. Audio is skipped,
    // so a paused seek shows the new picture without playing a burst.
    bool step();

    // True while a frame is being clocked into the panel. The touch
    // layer must not poll the controller during that window.
    bool isPushing() const { return _pushing; }

    // ---- state ----
    float position() const;
    float measuredFps() const { return _measuredFps; }
    uint32_t currentFrame() const { return _curFrame; }
    const char *error() const { return _error; }

    // True when the last failed tick was a card I/O error rather than the
    // normal end of the file. The app uses this to show "card error" and to
    // try a remount instead of silently skipping to the next clip.
    bool ioError() const { return _ioError; }

    // Re-send the last decoded frame (used when closing an overlay).
    void redraw();

    // 1.0 = native size, >1 crops to fill the panel
    void  setZoom(float z) { _zoom = z; }
    float zoom() const { return _zoom; }

    // On-screen-display hole: frame pushes skip this rectangle, so a small
    // readout (volume pill, toast) drawn there stays visible over moving
    // video without flicker. w/h of 0 disables it.
    void setOsdHole(int x, int y, int w, int h);
    void clearOsdHole() { _holeW = 0; _holeH = 0; }

private:
    struct Info {
        uint16_t width = 0, height = 0;
        float    fps = 15.0f;
        uint32_t frames = 0;
        uint32_t usPerFrame = 66667;
        uint32_t audioRate = 0;
        uint8_t  audioChannels = 0;
        uint8_t  audioBits = 16;
    };

    static int jpegDrawCb(JPEGDRAW *p);

    bool parseHeaders();
    bool parseHdrl(uint32_t size);
    bool parseStrl(uint32_t size);
    bool buildIndex(uint32_t idx1Offset, uint32_t idx1Size);
    bool scanIndex();
    bool readChunk(bool withAudio = true);   // one chunk: audio queued, or video staged
    bool decodeStaged();
    void rebaseClock();

    bool _pushing = false;

    TFT_eSPI  *_tft = nullptr;
    AudioOut  *_audio = nullptr;
    File       _file;
    Info       _info;

    bool _open = false;
    bool _playing = false;
    bool _loop = true;
    bool _eof = false;
    bool _ioError = false;

    uint32_t _moviStart = 0;
    uint32_t _moviEnd = 0;

    uint32_t *_frameOffsets = nullptr;
    uint32_t  _frameCount = 0;
    uint32_t  _curFrame = 0;

    uint16_t *_fb = nullptr;         // RGB565 frame, PSRAM
    uint16_t *_fb2 = nullptr;        // scaled frame for zoom, PSRAM
    uint8_t  *_jpegBuf = nullptr;    // staged frame, PSRAM
    size_t    _stagedLen = 0;
    uint32_t  _audioRem = 0;         // unread PCM bytes left in current 01wb chunk
    bool      _audioPad = false;     // trailing pad byte after _audioRem hits 0
    bool      _audioWait = false;    // ring was full; stop spinning tick()
    float     _zoom = 1.0f;

    void pushFrame();
    void pushRows(const uint16_t *rows, int y0, int n);   // full-width rows, honours the OSD hole

    int16_t _holeX = 0, _holeY = 0, _holeW = 0, _holeH = 0;

    uint32_t _nextFrameUs = 0;
    uint32_t _fpsCount = 0;
    uint32_t _fpsWindow = 0;
    float    _measuredFps = 0;

    float    _duration = 0;
    const char *_error = "";
};
