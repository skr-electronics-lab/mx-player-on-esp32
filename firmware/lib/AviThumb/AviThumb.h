#pragma once

#include <Arduino.h>
#include <FS.h>

// =====================================================================
//  AviThumb - read just enough of an .avi to describe it, then decode
//  its first video frame into a small RGB565 tile for the library list.
//
//  Nothing here touches the audio or the display: it opens the file,
//  reads a few hundred bytes of headers, optionally decodes one JPEG,
//  and closes it again.
// =====================================================================

struct AviMeta {
    uint32_t fileSize = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    float    fps = 0.0f;
    uint32_t frames = 0;
    uint32_t durSec = 0;
    uint32_t firstFrame = 0;   // absolute offset of the first JPEG payload
    uint32_t frameBytes = 0;
    bool     ok = false;
};

class AviThumb {
public:
    // Predictable metadata without building the frame index.
    static bool probe(File &f, AviMeta &m);

    // Decode the first frame into dst (tw * th, native little-endian
    // RGB565 for LVGL), letterboxed on black.
    static bool render(File &f, const AviMeta &m, uint16_t *dst, int tw, int th);

    // Small on-card cache so the second boot does not decode anything.
    static bool loadCache(const char *name, const AviMeta &m, uint16_t *dst, int tw, int th);
    static bool saveCache(const char *name, const AviMeta &m, const uint16_t *src, int tw, int th);
    static void removeCache(const char *name);
};
