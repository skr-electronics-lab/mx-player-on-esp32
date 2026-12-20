#include "AviThumb.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <JPEGDEC.h>
#include <string.h>

// =====================================================================
//  AVI structure walker
//
//  RIFF 'AVI ' > LIST 'hdrl' > avih (fps, frame count)
//                           > LIST 'strl' > strh 'vids' (scale, rate)
//                                         > strf (width, height)
//              > LIST 'movi' > 00dc / 00db  <- first JPEG
//
//  All of it is little-endian and sits in the first few KB of the file.
// =====================================================================

namespace {

uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool readId(File &f, char id[5], uint32_t &size) {
    uint8_t b[8];
    if (f.read(b, 8) != 8) return false;
    memcpy(id, b, 4);
    id[4] = 0;
    size = rd32(b + 4);
    return true;
}

// Walk the children of a LIST body [start, end).
bool walkHdrl(File &f, uint32_t start, uint32_t end, AviMeta &m,
              uint32_t &usPerFrame, uint32_t &totalFrames) {
    uint32_t pos = start;
    bool inVideo = false;

    while (pos + 8 <= end) {
        f.seek(pos);
        char id[5];
        uint32_t sz;
        if (!readId(f, id, sz)) break;
        uint32_t body = f.position();
        uint32_t next = body + sz + (sz & 1);
        if (next <= pos) break;

        if (!strcmp(id, "avih") && sz >= 40) {
            uint8_t b[40];
            if (f.read(b, 40) == 40) {
                usPerFrame = rd32(b + 0);
                totalFrames = rd32(b + 16);
            }
        } else if (!strcmp(id, "LIST")) {
            char type[5] = {0};
            if (f.read((uint8_t *)type, 4) == 4 && !strcmp(type, "strl")) {
                // strl children
                uint32_t p = body + 4;
                uint32_t strlEnd = body + sz;
                while (p + 8 <= strlEnd) {
                    f.seek(p);
                    char cid[5];
                    uint32_t csz;
                    if (!readId(f, cid, csz)) break;
                    uint32_t cbody = f.position();
                    uint32_t cnext = cbody + csz + (csz & 1);
                    if (cnext <= p) break;

                    if (!strcmp(cid, "strh") && csz >= 48) {
                        uint8_t b[48];
                        if (f.read(b, 48) == 48) {
                            inVideo = !memcmp(b, "vids", 4);
                            if (inVideo) {
                                uint32_t scale = rd32(b + 20);
                                uint32_t rate = rd32(b + 24);
                                if (scale && rate && !m.fps) m.fps = (float)rate / (float)scale;
                            }
                        }
                    } else if (!strcmp(cid, "strf") && inVideo && csz >= 12) {
                        uint8_t b[12];
                        if (f.read(b, 12) == 12) {
                            m.width = (uint16_t)rd32(b + 4);
                            m.height = (uint16_t)rd32(b + 8);
                        }
                    }
                    p = cnext;
                }
            }
        }
        pos = next;
    }
    return true;
}

// Find the first 00dc/00db payload inside movi, descending into rec lists.
bool findFirstFrame(File &f, uint32_t start, uint32_t end, AviMeta &m, int depth) {
    if (depth > 3) return false;
    uint32_t pos = start;
    while (pos + 8 <= end) {
        f.seek(pos);
        char id[5];
        uint32_t sz;
        if (!readId(f, id, sz)) return false;
        uint32_t body = f.position();
        uint32_t next = body + sz + (sz & 1);
        if (next <= pos) return false;

        if (!strcmp(id, "00dc") || !strcmp(id, "00db")) {
            m.firstFrame = body;
            m.frameBytes = sz;
            return sz > 0;
        }
        if (!strcmp(id, "LIST")) {
            char type[5] = {0};
            if (f.read((uint8_t *)type, 4) == 4 && !strcmp(type, "rec ")) {
                if (findFirstFrame(f, body + 4, body + sz, m, depth + 1)) return true;
            }
        }
        pos = next;
    }
    return false;
}

// ---- thumbnail decode ----
uint16_t *g_dstBits = nullptr;
int g_dstW = 0, g_dstH = 0;

int thumbDrawCb(JPEGDRAW *p) {
    for (int y = 0; y < p->iHeight; y++) {
        int dy = p->y + y;
        if (dy < 0 || dy >= g_dstH) continue;
        for (int x = 0; x < p->iWidth; x++) {
            int dx = p->x + x;
            if (dx < 0 || dx >= g_dstW) continue;
            g_dstBits[(size_t)dy * g_dstW + dx] = p->pPixels[(size_t)y * p->iWidth + x];
        }
    }
    return 1;
}

uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

#pragma pack(push, 1)
struct CacheHdr {
    char     magic[4];
    uint16_t tw, th;
    uint32_t srcSize;
    uint32_t firstFrame;
};
#pragma pack(pop)

void cachePathFor(const char *name, char *out, size_t n) {
    snprintf(out, n, "/mxplayer/thumbs/%08x.rt3", (unsigned)fnv1a(name));
}

}  // namespace

// =====================================================================
bool AviThumb::probe(File &f, AviMeta &m) {
    m = AviMeta();
    if (!f) return false;

    m.fileSize = f.size();
    f.seek(0);

    uint8_t hdr[12];
    if (f.read(hdr, 12) != 12) return false;
    if (memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "AVI ", 4)) return false;

    uint32_t usPerFrame = 0, totalFrames = 0;
    uint32_t moviStart = 0, moviEnd = 0;

    uint32_t pos = 12;
    while (pos + 8 <= m.fileSize) {
        f.seek(pos);
        char id[5];
        uint32_t sz;
        if (!readId(f, id, sz)) break;
        uint32_t body = f.position();
        uint32_t next = body + sz + (sz & 1);
        if (next <= pos) break;

        if (!strcmp(id, "LIST")) {
            char type[5] = {0};
            if (f.read((uint8_t *)type, 4) == 4) {
                if (!strcmp(type, "hdrl")) {
                    walkHdrl(f, body + 4, body + sz, m, usPerFrame, totalFrames);
                } else if (!strcmp(type, "movi")) {
                    moviStart = body + 4;
                    moviEnd = body + sz;
                }
            }
        }
        pos = next;
    }

    if (usPerFrame) m.fps = 1000000.0f / (float)usPerFrame;
    if (m.fps <= 0.5f || m.fps > 120.0f) m.fps = 15.0f;
    m.frames = totalFrames;
    if (!m.frames && moviStart < moviEnd) {
        m.frames = 1;  // unknown, but playable
    }
    if (m.fps > 0.0f) m.durSec = (uint32_t)((float)m.frames / m.fps + 0.5f);

    if (moviStart && moviEnd) findFirstFrame(f, moviStart, moviEnd, m, 0);

    m.ok = (m.width > 0 && m.height > 0 && m.firstFrame > 0);
    return m.ok;
}

bool AviThumb::render(File &f, const AviMeta &m, uint16_t *dst, int tw, int th) {
    if (!m.ok || !dst || tw <= 0 || th <= 0) return false;
    if (m.frameBytes == 0 || m.frameBytes > 96 * 1024) return false;

    uint8_t *jpg = (uint8_t *)malloc(m.frameBytes);
    if (!jpg) return false;

    f.seek(m.firstFrame);
    size_t got = f.read(jpg, m.frameBytes);
    if (got < 64) { free(jpg); return false; }

    // Decode at the highest scale that is still cheap. On PSRAM-less classic
    // ESP32 (mini build), half-scale decode keeps thumbnail RAM tiny while
    // staying sharper than the 40x28 mini tile.
    int opts = 0, div = 1;
#if defined(BOARD_MINI_ST7735)
    if (m.width >= tw * 2 || m.height >= th * 2) { opts = JPEG_SCALE_HALF;    div = 2; }
    if (m.width > 480 || m.height > 360)         { opts = JPEG_SCALE_QUARTER; div = 4; }
    if (m.width > 960 || m.height > 720)         { opts = JPEG_SCALE_EIGHTH;  div = 8; }
#else
    if (m.width > 640 || m.height > 480)  { opts = JPEG_SCALE_HALF;    div = 2; }
    if (m.width > 1280 || m.height > 960) { opts = JPEG_SCALE_QUARTER; div = 4; }
#endif

    int sw = (m.width + div - 1) / div;
    int sh = (m.height + div - 1) / div;
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;

    uint16_t *small = (uint16_t *)heap_caps_malloc((size_t)sw * sh * 2, MALLOC_CAP_SPIRAM);
    if (!small) small = (uint16_t *)malloc((size_t)sw * sh * 2);
    if (!small) { free(jpg); return false; }
    memset(small, 0, (size_t)sw * sh * 2);

    g_dstBits = small;
    g_dstW = sw;
    g_dstH = sh;

    // JPEGDEC carries ~16 KB of MCU buffers. It must not live on the
    // Arduino loop stack (8 KB) - that is an instant stack overflow.
    static JPEGDEC jpeg;
    bool decoded = false;
    if (jpeg.openRAM(jpg, (int)got, thumbDrawCb)) {
        // LVGL is built with LV_COLOR_16_SWAP=1 on this panel, so image data
        // must be byte-swapped RGB565. Little-endian tiles render as noise.
        jpeg.setPixelType(RGB565_BIG_ENDIAN);
        decoded = jpeg.decode(0, 0, opts) == 1;
        jpeg.close();
    }
    g_dstBits = nullptr;

    if (!decoded) { free(small); free(jpg); return false; }

    // letterbox into the tile
    float sx = (float)tw / (float)sw;
    float sy = (float)th / (float)sh;
    float s = sx < sy ? sx : sy;
    int dw = (int)(sw * s + 0.5f);
    int dh = (int)(sh * s + 0.5f);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int ox = (tw - dw) / 2;
    int oy = (th - dh) / 2;

    memset(dst, 0, (size_t)tw * th * 2);
    for (int y = 0; y < dh; y++) {
        const uint16_t *srcRow = small + (size_t)((int64_t)y * sh / dh) * sw;
        uint16_t *dstRow = dst + (size_t)(y + oy) * tw + ox;
        for (int x = 0; x < dw; x++) {
            dstRow[x] = srcRow[(int64_t)x * sw / dw];
        }
    }

    free(small);
    free(jpg);
    return true;
}

bool AviThumb::loadCache(const char *name, const AviMeta &m, uint16_t *dst, int tw, int th) {
    char path[64];
    cachePathFor(name, path, sizeof(path));
    if (!SD.exists(path)) return false;

    File f = SD.open(path, FILE_READ);
    if (!f) return false;

    CacheHdr h;
    bool ok = f.read((uint8_t *)&h, sizeof(h)) == sizeof(h) &&
              !memcmp(h.magic, "RTH3", 4) &&
              h.tw == tw && h.th == th &&
              h.srcSize == m.fileSize && h.firstFrame == m.firstFrame;

    if (ok) {
        size_t want = (size_t)tw * th * 2;
        ok = f.read((uint8_t *)dst, want) == want;
    }
    f.close();
    return ok;
}

bool AviThumb::saveCache(const char *name, const AviMeta &m, const uint16_t *src, int tw, int th) {
    if (!SD.exists("/mxplayer/thumbs")) return false;

    char path[64];
    cachePathFor(name, path, sizeof(path));

    File f = SD.open(path, FILE_WRITE);
    if (!f) return false;

    CacheHdr h;
    memcpy(h.magic, "RTH3", 4);
    h.tw = (uint16_t)tw;
    h.th = (uint16_t)th;
    h.srcSize = m.fileSize;
    h.firstFrame = m.firstFrame;

    bool ok = f.write((const uint8_t *)&h, sizeof(h)) == sizeof(h) &&
              f.write((const uint8_t *)src, (size_t)tw * th * 2) == (size_t)tw * th * 2;
    f.close();
    return ok;
}

void AviThumb::removeCache(const char *name) {
    char path[64];
    cachePathFor(name, path, sizeof(path));
    if (SD.exists(path)) SD.remove(path);
}
