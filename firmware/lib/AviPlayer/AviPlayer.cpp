#include "AviPlayer.h"
#include "AudioOut.h"
#include "app_config.h"

#include <SD.h>
#include <JPEGDEC.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <string.h>

#define TAG "AviPlayer"

static AviPlayer *s_active = nullptr;
static JPEGDEC    s_jpeg;

// ---------------------------------------------------------------------
//  little helpers
// ---------------------------------------------------------------------
static inline uint32_t fourcc(const char *s) {
    return (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8) |
           ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
}

static inline uint32_t le32(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint32_t rd32(File &f) {
    uint8_t b[4] = {0};
    f.read(b, 4);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static uint16_t rd16(File &f) {
    uint8_t b[2] = {0};
    f.read(b, 2);
    return (uint16_t)(b[0] | (b[1] << 8));
}
static void skip(File &f, uint32_t n) {
    f.seek(f.position() + n);
}

// ---------------------------------------------------------------------
//  JPEG -> RGB565 framebuffer
// ---------------------------------------------------------------------
int AviPlayer::jpegDrawCb(JPEGDRAW *p) {
    AviPlayer *self = s_active;
    if (!self || !self->_fb) return 0;

    const int stride = self->_info.width;
    const int fh = self->_info.height;
    const uint16_t *src = p->pPixels;

    for (int j = 0; j < p->iHeight; j++) {
        int row = p->y + j;
        if (row < 0 || row >= fh) { src += p->iWidth; continue; }
        int x = p->x;
        int w = p->iWidth;
        if (x < 0) { src += -x; w += x; x = 0; }
        if (x + w > stride) w = stride - x;
        if (w > 0) memcpy(self->_fb + (size_t)row * stride + x, src, (size_t)w * 2);
        src += p->iWidth;
    }
    return 1;
}

// ---------------------------------------------------------------------
//  open / close
// ---------------------------------------------------------------------
bool AviPlayer::open(const char *path) {
    close();
    _error = "";

    _file = SD.open(path, FILE_READ);
    if (!_file) { _error = "cannot open file"; return false; }

    if (!_fb) {
        _fb = (uint16_t *)heap_caps_malloc((size_t)MAX_VIDEO_W * MAX_VIDEO_H * 2, MALLOC_CAP_SPIRAM);
        if (!_fb) _fb = (uint16_t *)malloc((size_t)MAX_VIDEO_W * MAX_VIDEO_H * 2);
    }
    if (!_jpegBuf) {
        _jpegBuf = (uint8_t *)heap_caps_malloc(JPEG_BUF_SIZE, MALLOC_CAP_SPIRAM);
        if (!_jpegBuf) _jpegBuf = (uint8_t *)malloc(JPEG_BUF_SIZE);
    }
    if (!_fb || !_jpegBuf) { _error = "out of memory"; close(); return false; }

    if (!parseHeaders()) { close(); return false; }

    if (_info.width == 0 || _info.height == 0 || _info.width > MAX_VIDEO_W || _info.height > MAX_VIDEO_H) {
        _error = "unsupported frame size";
        close();
        return false;
    }

    if (_info.audioRate > AUDIO_MAX_RATE) {
        _error = "audio rate too high";
        close();
        return false;
    }

    _duration = (_info.fps > 0.01f) ? (float)_frameCount / _info.fps : 0;

    _curFrame = 0;
    _stagedLen = 0;
    _audioRem = 0;
    _audioPad = false;
    _audioWait = false;
    _eof = false;
    _playing = true;
    _open = true;
    _fpsCount = 0;
    _fpsWindow = millis();

    _file.seek(_moviStart);
    rebaseClock();
    ESP_LOGI(TAG, "%s %ux%u %.1ffps %u frames %lus audio %uHz/%uch",
          path, _info.width, _info.height, _info.fps, _frameCount,
          (unsigned)(_duration + 0.5f), _info.audioRate, _info.audioChannels);
    return true;
}

void AviPlayer::close() {
    _pushing = false;
    if (_file) _file.close();
    if (_frameOffsets) { free(_frameOffsets); _frameOffsets = nullptr; }
    // Keep _fb and _jpegBuf allocated across clips on all targets to prevent
    // repeated 40 KB / 28 KB heap fragmentation after playing several videos.
    _frameCount = 0;
    _open = false;
    _playing = false;
    _eof = false;
    _ioError = false;
    _stagedLen = 0;
    _audioRem = 0;
    _audioPad = false;
    _audioWait = false;
    _curFrame = 0;
    memset(&_info, 0, sizeof(_info));
}

// ---------------------------------------------------------------------
//  RIFF walking
// ---------------------------------------------------------------------
bool AviPlayer::parseHeaders() {
    _file.seek(0);

    uint32_t fsize = _file.size();
    uint8_t rh[12];
    if (_file.read(rh, 12) != (int)sizeof(rh)) {
        _ioError = true;
        _error = "card read error";
        return false;
    }
    uint32_t id = le32(rh);
    uint32_t riffSize = le32(rh + 4);
    uint32_t type = le32(rh + 8);
    if (id != fourcc("RIFF") || type != fourcc("AVI ")) {
        _error = "not an AVI file";
        return false;
    }

    // Never trust the header size over the real file size: a dead card can
    // return a size of 0xFFFFFFFF, and the walk below would never end.
    if (riffSize < 12 || riffSize > fsize) riffSize = (fsize > 8) ? fsize - 8 : 0;
    uint32_t idx1Off = 0, idx1Size = 0;
    bool haveHdrl = false, haveMovi = false;
    uint32_t end = 8 + riffSize;

    int guard = 512;
    while (guard-- > 0 && _file.position() + 8 <= end) {
        uint32_t pos = _file.position();
        uint8_t h[8];
        if (_file.read(h, 8) != (int)sizeof(h)) {
            _ioError = true;
            _error = "card read error";
            return false;
        }
        uint32_t cid = le32(h);
        uint32_t csz = le32(h + 4);
        uint32_t body = pos + 8;
        if (csz > end - body) { _error = "truncated AVI"; return false; }
        uint32_t next = body + csz + (csz & 1);

        if (cid == fourcc("LIST")) {
            uint32_t ltype = rd32(_file);
            uint32_t payload = csz - 4;
            if (ltype == fourcc("hdrl")) {
                if (!parseHdrl(payload)) return false;
                haveHdrl = true;
            } else if (ltype == fourcc("movi")) {
                _moviStart = _file.position();
                _moviEnd = _moviStart + payload;
                haveMovi = true;
            }
        } else if (cid == fourcc("idx1")) {
            idx1Off = _file.position();
            idx1Size = csz;
        }
        if (next <= pos) { _error = "truncated AVI"; return false; }
        _file.seek(next);
    }

    if (!haveHdrl || !haveMovi) { _error = "missing hdrl/movi"; return false; }
    if (_info.fps <= 0.01f) _info.fps = 15.0f;
    _info.usPerFrame = (uint32_t)(1000000.0f / _info.fps);
    if (_info.usPerFrame == 0) _info.usPerFrame = 66667;

    if (!buildIndex(idx1Off, idx1Size)) return false;
    if (_frameCount == 0) { _error = "no video frames"; return false; }
    return true;
}

bool AviPlayer::parseHdrl(uint32_t size) {
    uint32_t end = _file.position() + size;
    int guard = 256;
    while (guard-- > 0 && _file.position() + 8 <= end) {
        uint32_t pos = _file.position();
        uint32_t cid = rd32(_file);
        uint32_t csz = rd32(_file);
        uint32_t next = _file.position() + csz + (csz & 1);

        if (cid == fourcc("avih")) {
            _info.usPerFrame = rd32(_file);       // dwMicroSecPerFrame
            rd32(_file); rd32(_file); rd32(_file); // bytes/sec, padding, flags
            _info.frames = rd32(_file);           // dwTotalFrames
            rd32(_file); rd32(_file); rd32(_file); // initial, streams, bufSize
            _info.width = (uint16_t)rd32(_file);
            _info.height = (uint16_t)rd32(_file);
            if (_info.usPerFrame) _info.fps = 1000000.0f / (float)_info.usPerFrame;
        } else if (cid == fourcc("LIST")) {
            uint32_t ltype = rd32(_file);
            if (ltype == fourcc("strl")) {
                if (!parseStrl(csz - 4)) return false;
            }
        }
        if (next <= pos || next > end) break;
        _file.seek(next);
    }
    return true;
}

bool AviPlayer::parseStrl(uint32_t size) {
    uint32_t end = _file.position() + size;
    char streamType[5] = {0};

    // first pass: strh gives the stream type
    uint32_t save = _file.position();
    int guard = 64;
    while (guard-- > 0 && _file.position() + 8 <= end) {
        uint32_t pos = _file.position();
        uint32_t cid = rd32(_file);
        uint32_t csz = rd32(_file);
        uint32_t next = _file.position() + csz + (csz & 1);
        if (cid == fourcc("strh")) {
            _file.read((uint8_t *)streamType, 4);
            streamType[4] = 0;
            // dwScale / dwRate / dwLength
            rd32(_file); rd32(_file);            // fccHandler, dwFlags
            rd16(_file); rd16(_file);            // priority, language
            rd32(_file);                         // initial frames
            uint32_t scale = rd32(_file);
            uint32_t rate  = rd32(_file);
            rd32(_file);                         // start
            uint32_t length = rd32(_file);
            if (strncmp(streamType, "vids", 4) == 0) {
                if (scale && rate) _info.fps = (float)rate / (float)scale;
                if (length && (!_info.frames || length > _info.frames)) _info.frames = length;
            } else if (strncmp(streamType, "auds", 4) == 0) {
                if (scale && rate) _info.audioRate = rate / scale;
            }
        } else if (cid == fourcc("strf")) {
            if (strncmp(streamType, "auds", 4) == 0 && csz >= 16) {
                rd16(_file);                       // wFormatTag
                _info.audioChannels = (uint8_t)rd16(_file);
                _info.audioRate = rd32(_file);
                rd32(_file);                       // avg bytes/sec
                rd16(_file);                       // block align
                _info.audioBits = (uint8_t)rd16(_file);
            }
        }
        if (next <= pos || next > end) break;
        _file.seek(next);
    }
    _file.seek(save);
    return true;
}

// ---------------------------------------------------------------------
//  frame index
// ---------------------------------------------------------------------
bool AviPlayer::buildIndex(uint32_t idx1Offset, uint32_t idx1Size) {
    uint32_t fsize = _file.size();
    if (idx1Offset && idx1Offset < fsize) {
        // The index size comes from the file itself; clamp it so a corrupt
        // or half-read header cannot ask us to scan millions of entries.
        if (idx1Size > fsize - idx1Offset) idx1Size = fsize - idx1Offset;
        if (idx1Size > 3200000UL) idx1Size = 3200000UL;      // 200k entries
    } else {
        idx1Size = 0;
    }
    if (!idx1Offset || idx1Size < 16) return scanIndex();

    // idx1 is read in 512-byte blocks (32 entries) rather than four 4-byte
    // reads per entry, and only once: the old code walked the whole index up
    // to three times, which made opening a long clip take seconds on a slow
    // SPI card.
    const uint32_t entries = idx1Size / 16;
    const uint32_t PER_BLK = 32;
    uint8_t blk[PER_BLK * 16];

    // 1) first video entry -> which base its offsets are relative to
    uint32_t firstOff = 0;
    bool got = false;
    _file.seek(idx1Offset);
    for (uint32_t i = 0; i < entries && !got;) {
        uint32_t n = entries - i < PER_BLK ? entries - i : PER_BLK;
        if (_file.read(blk, n * 16) != (int)(n * 16)) break;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t ckid = le32(blk + k * 16);
            if (ckid == fourcc("00dc") || ckid == fourcc("00db")) {
                firstOff = le32(blk + k * 16 + 8);
                got = true;
                break;
            }
        }
        i += n;
    }
    if (!got || firstOff >= fsize) return scanIndex();

    // dwChunkOffset is relative to the 'movi' FOURCC in most files (ffmpeg),
    // but a few muxers use the data start instead. Probe each candidate and
    // keep the one that lands on a video chunk.
    const int32_t bases[3] = { -4, 0, 8 };
    bool haveBase = false;
    uint32_t base = 0;
    for (int attempt = 0; attempt < 3 && !haveBase; attempt++) {
        base = (uint32_t)((int32_t)_moviStart + bases[attempt]);
        _file.seek(base + firstOff);
        uint32_t probe = rd32(_file);
        haveBase = (probe == fourcc("00dc") || probe == fourcc("00db"));
    }
    if (!haveBase) return scanIndex();

    // 2) one pass to fill the table. Size it from the header's frame count
    //    (video entries only, which matters on PSRAM-less boards) and grow if
    //    the header under-reported.
    uint32_t cap = _info.frames ? _info.frames + 8 : 512;
    if (cap > entries) cap = entries;
    _frameOffsets = (uint32_t *)heap_caps_malloc(sizeof(uint32_t) * (cap + 1), MALLOC_CAP_SPIRAM);
    if (!_frameOffsets) _frameOffsets = (uint32_t *)malloc(sizeof(uint32_t) * (cap + 1));
    if (!_frameOffsets) { _error = "index alloc"; return false; }

    _frameCount = 0;
    _file.seek(idx1Offset);
    for (uint32_t i = 0; i < entries;) {
        uint32_t n = entries - i < PER_BLK ? entries - i : PER_BLK;
        if (_file.read(blk, n * 16) != (int)(n * 16)) {
            if (_frameCount == 0) { _ioError = true; _error = "card read error"; return false; }
            break;                                   // keep what we have
        }
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t *e = blk + k * 16;
            uint32_t ckid = le32(e);
            if (ckid != fourcc("00dc") && ckid != fourcc("00db")) continue;
            uint32_t off = le32(e + 8);
            if (base + off + 8 >= fsize) continue;
            if (_frameCount >= cap) {
                uint32_t ncap = cap + cap / 2 + 64;
                if (ncap > entries) ncap = entries;
                if (ncap <= cap) break;
                uint32_t *grown = (uint32_t *)realloc(_frameOffsets, sizeof(uint32_t) * (ncap + 1));
                if (!grown) break;
                _frameOffsets = grown;
                cap = ncap;
            }
            _frameOffsets[_frameCount++] = base + off;
        }
        i += n;
    }
    if (_frameCount) return true;

    free(_frameOffsets);
    _frameOffsets = nullptr;
    return scanIndex();
}

bool AviPlayer::scanIndex() {
    uint32_t cap = 256;
    if (!_frameOffsets) {
        _frameOffsets = (uint32_t *)heap_caps_malloc(sizeof(uint32_t) * cap, MALLOC_CAP_SPIRAM);
        if (!_frameOffsets) _frameOffsets = (uint32_t *)malloc(sizeof(uint32_t) * cap);
    }
    if (!_frameOffsets) { _error = "index alloc"; return false; }

    _frameCount = 0;
    uint32_t pos = _moviStart;
    int guard = 200000;                          // a frame index is never longer
    while (--guard > 0 && pos + 8 <= _moviEnd) {
        _file.seek(pos);
        uint32_t cid = rd32(_file);
        uint32_t csz = rd32(_file);
        if (csz > _moviEnd - pos - 8) break;     // corrupt size: stop, do not wrap
        if (cid == fourcc("00dc") || cid == fourcc("00db")) {
            if (_frameCount >= cap) {
                uint32_t ncap = cap * 2;
                uint32_t *grown = (uint32_t *)realloc(_frameOffsets, sizeof(uint32_t) * ncap);
                if (!grown) break;
                _frameOffsets = grown;
                cap = ncap;
            }
            _frameOffsets[_frameCount++] = pos;
        }
        uint32_t step = 8 + csz + (csz & 1);
        if (step <= 8) break;                    // zero-size chunk: no progress
        pos += step;
    }
    return _frameCount > 0;
}

// ---------------------------------------------------------------------
//  streaming
// ---------------------------------------------------------------------
void AviPlayer::rebaseClock() {
    _nextFrameUs = micros();
    _fpsCount = 0;
    _fpsWindow = millis();
}

bool AviPlayer::readChunk(bool withAudio) {
    _audioWait = false;
    if (_stagedLen) return true;                 // already holding a frame

    // Resume a partially streamed audio chunk without seeking or re-reading
    // its header. Handles chunks larger than the ring buffer and avoids
    // dropping mono->stereo widened samples when the ring is nearly full.
    if (_audioRem > 0) {
        if (!withAudio || !_audio || !_audio->running() || !_info.audioRate) {
            _file.seek(_file.position() + _audioRem + (_audioPad ? 1 : 0));
            _audioRem = 0;
            _audioPad = false;
        } else {
            const size_t mult = (_info.audioChannels < 2) ? 2 : 1;
            const size_t align = (_info.audioChannels < 2) ? 2 : 4;
            while (_audioRem > 0) {
                size_t room = _audio->freeBytes();
                size_t chunk = _audioRem > 1024 ? 1024 : _audioRem;
                if (chunk > align) chunk -= (chunk % align);
                // FreeRTOS bytebuf reserves ~8 B per item; keep 16 B margin.
                size_t need = chunk * mult + 16;
                if (room < need) {
                    // Try a smaller aligned slice before yielding to the main loop.
                    if (room <= 16 + align * mult) {
                        _audioWait = true;
                        return true;
                    }
                    size_t fit = (room - 16) / mult;
                    fit -= (fit % align);
                    if (fit == 0) {
                        _audioWait = true;
                        return true;
                    }
                    if (fit < chunk) chunk = fit;
                    if (chunk > _audioRem) chunk = _audioRem;
                }
                int16_t tmp[512];
                uint32_t curPos = _file.position();
                size_t n = _file.read((uint8_t *)tmp, chunk);
                if (n != chunk) {
                    delay(2);
                    _file.seek(curPos);
                    n = _file.read((uint8_t *)tmp, chunk);
                }
                if (n != chunk) {
                    _ioError = true;
                    _audioRem = 0;
                    _audioPad = false;
                    return false;
                }
                _audio->write(tmp, n / 2);
                _audioRem -= n;
            }
            if (_audioPad) _file.seek(_file.position() + 1);
            _audioPad = false;
            return true;
        }
    }

    // Every pass must advance by at least one chunk header, and the whole
    // call is bounded by a hop count and a time box. A card that starts
    // returning garbage used to trap this loop for ever: the 8-byte header
    // read failed, the size field stayed 0, seek() did not move, and the
    // UI never got the loop back (frozen frame, dead touch).
    const uint32_t t0 = millis();
    for (int hops = 0; hops < 256; hops++) {
        uint32_t pos = _file.position();
        if (pos < _moviStart || pos + 8 > _moviEnd) return false;
        if ((millis() - t0) > 60) return true;   // no frame yet, retry next tick

        uint8_t hdr[8];
        int hgot = _file.read(hdr, 8);
        if (hgot != (int)sizeof(hdr)) {
            // One clean retry handles transient SPI glitches on jumper wiring.
            delay(2);
            _file.seek(pos);
            hgot = _file.read(hdr, 8);
            if (hgot != (int)sizeof(hdr)) { _ioError = true; return false; }
        }

        uint32_t cid = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                       ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        uint32_t csz = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                       ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);

        uint32_t body = pos + 8;
        // A chunk must fit inside movi and must move forward. A dying card
        // returns 0xFF for the size field; rejecting it here means the loop
        // exits instead of seeking in circles.
        if (csz > _moviEnd - body) { _ioError = true; return false; }
        uint32_t next = body + csz + (csz & 1);
        if (next <= pos) { _ioError = true; return false; }

        if (cid == fourcc("00dc") || cid == fourcc("00db")) {
            // A zero-length video chunk is a placeholder for a frame the
            // converter dropped (ffmpeg does this when -r drops frames).
            // It is not the end of the file: skip it and keep reading.
            if (csz == 0) {
                _file.seek(next);
                continue;
            }
            if (csz > JPEG_BUF_SIZE) {           // too big - drop it
                _file.seek(next);
                continue;
            }
            size_t got = _file.read(_jpegBuf, csz);
            if (got != csz) {                    // one retry for transient SPI drop
                delay(2);
                _file.seek(body);
                got = _file.read(_jpegBuf, csz);
            }
            if (got != csz) {                    // real card trouble
                _stagedLen = 0;
                _ioError = true;
                return false;
            }
            _stagedLen = got;
            if (csz & 1) _file.seek(next);       // avoid redundant seek on aligned chunks
            return true;
        }

        if (cid == fourcc("01wb") && withAudio && _audio && _audio->running() && _info.audioRate) {
            _audioRem = csz;
            _audioPad = (csz & 1) != 0;
            return readChunk(true);
        }

        _file.seek(next);                        // unknown / other stream
    }

    // Hundreds of header-only chunks in a row is not a playable file.
    _ioError = true;
    return false;
}

bool AviPlayer::decodeStaged() {
    if (!_stagedLen) return false;
    s_active = this;

    bool ok = false;
    if (s_jpeg.openRAM(_jpegBuf, (int)_stagedLen, jpegDrawCb)) {
        s_jpeg.setPixelType(RGB565_BIG_ENDIAN);
        ok = s_jpeg.decode(0, 0, 0) == 1;
        s_jpeg.close();
    }
    _stagedLen = 0;
    s_active = nullptr;

    if (ok) pushFrame();
    return ok;
}

// ---------------------------------------------------------------------
//  OSD hole: full-width rows are pushed around a protected rectangle
// ---------------------------------------------------------------------
void AviPlayer::setOsdHole(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    if (w <= 0 || h <= 0) { clearOsdHole(); return; }
    _holeX = x; _holeY = y; _holeW = w; _holeH = h;
}

// Caller holds startWrite(). rows points at row y0 of a SCR_W-wide buffer.
void AviPlayer::pushRows(const uint16_t *rows, int y0, int n) {
    while (n > 0) {
        const int hy0 = _holeY, hy1 = _holeY + _holeH;
        if (_holeW <= 0 || _holeH <= 0 || y0 + n <= hy0 || y0 >= hy1) {
            _tft->setAddrWindow(0, y0, SCR_W, n);
            _tft->pushColors((uint16_t *)rows, (uint32_t)SCR_W * n, false);
            return;
        }
        if (y0 < hy0) {                               // band above the hole
            int a = hy0 - y0;
            _tft->setAddrWindow(0, y0, SCR_W, a);
            _tft->pushColors((uint16_t *)rows, (uint32_t)SCR_W * a, false);
            rows += (size_t)a * SCR_W; y0 += a; n -= a;
            continue;
        }
        int in = hy1 - y0;                            // rows beside the hole
        if (in > n) in = n;
        const int lx = _holeX, rx = _holeX + _holeW;
        if (lx > 0) {
            _tft->setAddrWindow(0, y0, lx, in);
            for (int r = 0; r < in; r++) _tft->pushColors((uint16_t *)rows + (size_t)r * SCR_W, lx, false);
        }
        if (rx < SCR_W) {
            _tft->setAddrWindow(rx, y0, SCR_W - rx, in);
            for (int r = 0; r < in; r++) _tft->pushColors((uint16_t *)rows + (size_t)r * SCR_W + rx, SCR_W - rx, false);
        }
        rows += (size_t)in * SCR_W; y0 += in; n -= in;
    }
}

// Push _fb to the panel: 1:1 when the frame is exactly the screen size,
// otherwise nearest-neighbour into _fb2 with cropping (zoom) or centring.
void AviPlayer::pushFrame() {
    if (!_tft || !_fb) return;

    const int w = _info.width, h = _info.height;

    if (_zoom <= 1.001f && w == SCR_W && h == SCR_H) {
        _pushing = true;
        _tft->startWrite();
        pushRows(_fb, 0, SCR_H);
        _tft->endWrite();
        _pushing = false;
        return;
    }

    int dw = (int)((float)w * _zoom + 0.5f);
    int dh = (int)((float)h * _zoom + 0.5f);
    if (dw < 1) dw = w;
    if (dh < 1) dh = h;
    const int offX = (SCR_W - dw) / 2;
    const int offY = (SCR_H - dh) / 2;

    const uint32_t stepX = (uint32_t)(((uint64_t)w << 16) / (uint32_t)dw);
    const uint32_t stepY = (uint32_t)(((uint64_t)h << 16) / (uint32_t)dh);

#if defined(BOARD_MINI_ST7735)
    // Stream scaled 8-row strips (2.5 KB) instead of 128 tiny 1-row SPI writes
    // — much smoother zoom playback without allocating a 40 KB _fb2 buffer.
    static const int STRIP_H = 8;
    uint16_t strip[SCR_W * STRIP_H];
    _pushing = true;
    _tft->startWrite();
    for (int dy0 = 0; dy0 < SCR_H; dy0 += STRIP_H) {
        int rows = (dy0 + STRIP_H <= SCR_H) ? STRIP_H : (SCR_H - dy0);
        for (int r = 0; r < rows; r++) {
            int dy = dy0 + r;
            uint16_t *line = strip + r * SCR_W;
            int syi = dy - offY;
            if (syi < 0 || syi >= dh) {
                memset(line, 0, SCR_W * 2);
                continue;
            }
            uint32_t sy = ((uint32_t)syi * stepY) >> 16;
            if (sy >= (uint32_t)h) sy = h - 1;
            const uint16_t *src = _fb + (size_t)sy * w;
            int sxi = -offX;
            for (int dx = 0; dx < SCR_W; dx++, sxi++) {
                if (sxi < 0 || sxi >= dw) { line[dx] = 0; continue; }
                uint32_t sx = ((uint32_t)sxi * stepX) >> 16;
                if (sx >= (uint32_t)w) sx = w - 1;
                line[dx] = src[sx];
            }
        }
        pushRows(strip, dy0, rows);
    }
    _tft->endWrite();
    _pushing = false;
    return;
#else
    if (!_fb2) {
        _fb2 = (uint16_t *)heap_caps_malloc((size_t)SCR_W * SCR_H * 2, MALLOC_CAP_SPIRAM);
        if (!_fb2) _fb2 = (uint16_t *)malloc((size_t)SCR_W * SCR_H * 2);
        if (!_fb2) return;
    }

    for (int dy = 0; dy < SCR_H; dy++) {
        uint16_t *dst = _fb2 + (size_t)dy * SCR_W;
        int syi = dy - offY;
        if (syi < 0 || syi >= dh) { memset(dst, 0, SCR_W * 2); continue; }

        uint32_t sy = ((uint32_t)syi * stepY) >> 16;
        if (sy >= (uint32_t)h) sy = h - 1;
        const uint16_t *src = _fb + (size_t)sy * w;

        int sxi = -offX;
        for (int dx = 0; dx < SCR_W; dx++, sxi++) {
            if (sxi < 0 || sxi >= dw) { dst[dx] = 0; continue; }
            uint32_t sx = ((uint32_t)sxi * stepX) >> 16;
            if (sx >= (uint32_t)w) sx = w - 1;
            dst[dx] = src[sx];
        }
    }

    _pushing = true;
    _tft->startWrite();
    pushRows(_fb2, 0, SCR_H);
    _tft->endWrite();
    _pushing = false;
#endif
}

bool AviPlayer::step() {
    if (!_open) return false;

    // Used to preview a seek while the finger is on the bar, so it must
    // return quickly: one frame plus a short read budget, never 96 chunks.
    uint32_t t0 = millis();
    int guard = 96;
    while (!_stagedLen && guard-- > 0 && !_eof && (millis() - t0) < 40) {
        if (!readChunk(false)) break;
    }
    if (!_stagedLen) return false;

    bool ok = decodeStaged();
    _curFrame++;
    _nextFrameUs = micros();
    return ok;
}

bool AviPlayer::tick() {
    if (!_open) return false;
    if (!_playing) return true;

    uint32_t now = micros();

    // -----------------------------------------------------------------
    //  With audio the sound is the clock, not the wall clock.
    //
    //  Reading the AVI advances both streams, so a frame that is slow to
    //  decode used to hold back the audio: the ring ran dry, the I2S DMA
    //  underran and replayed its last buffer, which is the repeated
    //  syllable artefact. Now the ring is topped up to a target and a
    //  frame that is in the way is dropped when the ring gets low. Sound
    //  stays continuous; the picture loses frames instead.
    // -----------------------------------------------------------------
    if (_audio && _audio->running() && _info.audioRate) {
#if defined(BOARD_MINI_ST7735)
        const size_t RING_TARGET = (AUDIO_RING_SIZE * 2) / 3;   // ~8 KB ring + 12 KB DMA (~230 ms)
        const size_t RING_LOW    = AUDIO_RING_SIZE / 5;         // only drop below ~2.4 KB
#else
        const size_t RING_TARGET = 18 * 1024;   // ~200 ms queued
        const size_t RING_LOW    = 8 * 1024;    // ~90 ms
#endif

        int guard = 64;
        int drawn = 0;
        // Time box as well as an iteration count: a failing SD read can take
        // hundreds of ms, and 64 of those would freeze the UI for seconds.
        uint32_t t0 = millis();
        while (guard-- > 0 && !_eof && _audio->queuedBytes() < RING_TARGET &&
               (millis() - t0) < 40) {
            if (_stagedLen) {
                // Never hold the main loop for more than two frames: the
                // touch layer is polled between ticks and a 400 ms block
                // makes every tap invisible.
                if (drawn >= 1) break;

                if (_audio->queuedBytes() < RING_LOW) {
                    _stagedLen = 0;        // drop: audio must not stutter
                    _curFrame++;
                } else {
                    decodeStaged();
                    _curFrame++;
                }
                drawn++;
                _nextFrameUs = now;

                _fpsCount++;
                uint32_t ms = millis();
                if (ms - _fpsWindow >= 1000) {
                    _measuredFps = _fpsCount * 1000.0f / (float)(ms - _fpsWindow);
                    _fpsCount = 0;
                    _fpsWindow = ms;
                }
                continue;
            }

            if (!readChunk()) {
                if (_ioError) break;             // card failed: surface it
                if (_loop) { seekTo(0); continue; }
                _eof = true;
                break;
            }
            if (_audioWait) break;               // ring full: yield instead of spinning SD
        }

        if ((_eof || _ioError) && !_stagedLen) return false;
        return true;
    }

    // -----------------------------------------------------------------
    //  No audio: pace on the wall clock exactly as before.
    // -----------------------------------------------------------------
    int guard = 64;
    while (--guard > 0 && !_stagedLen && !_eof) {
        if (!readChunk()) {
            if (_ioError) break;
            if (_loop) { seekTo(0); continue; }
            _eof = true;
            break;
        }
    }

    if (_stagedLen && (int32_t)(now - _nextFrameUs) >= 0) {
        decodeStaged();
        _curFrame++;
        _nextFrameUs += _info.usPerFrame;

        // ran badly late? resync instead of trying to catch up
        if ((int32_t)(now - _nextFrameUs) > (int32_t)(_info.usPerFrame * 2))
            _nextFrameUs = now;

        _fpsCount++;
        uint32_t ms = millis();
        if (ms - _fpsWindow >= 1000) {
            _measuredFps = _fpsCount * 1000.0f / (float)(ms - _fpsWindow);
            _fpsCount = 0;
            _fpsWindow = ms;
        }
    }

    if ((_eof || _ioError) && !_stagedLen) return false;
    return true;
}

void AviPlayer::seekTo(float seconds) {
    if (!_open || !_frameOffsets || _frameCount == 0) return;
    if (seconds < 0) seconds = 0;
    if (_duration > 0 && seconds > _duration) seconds = _duration;

    uint32_t frame = (uint32_t)(seconds * _info.fps);
    if (frame >= _frameCount) frame = _frameCount - 1;

    _file.seek(_frameOffsets[frame]);
    _curFrame = frame;
    _stagedLen = 0;
    _audioRem = 0;
    _audioPad = false;
    _audioWait = false;
    _eof = false;
    if (_audio) _audio->flush();
    rebaseClock();
}

float AviPlayer::position() const {
    if (!_open || _info.fps <= 0.01f) return 0;
    return (float)_curFrame / _info.fps;
}

void AviPlayer::redraw() {
    pushFrame();
}
