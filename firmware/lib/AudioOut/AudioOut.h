#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/ringbuf.h>

// =====================================================================
//  AudioOut - PCM playback to the MAX98357A
//
//  A background task drains a ring buffer into I2S, so the video loop
//  never blocks on audio. Caller pushes signed 16-bit PCM; mono is
//  widened to stereo on the way in (the MAX98357A needs a stereo frame,
//  whichever channel its SD pin selects).
// =====================================================================
class AudioOut {
public:
    bool begin(uint32_t sampleRate, uint8_t channels = 1);
    void end();

    // Push interleaved 16-bit PCM. Returns bytes actually queued.
    size_t write(const int16_t *pcm, size_t samples);

    // Free space in the ring, in bytes (stereo frames).
    size_t freeBytes() const;
    size_t queuedBytes() const;
    void   flush();

    void    setVolume(uint8_t vol);   // 0..100
    uint8_t volume() const { return _volume; }

    // +4 dB digital gain for quiet clips; clips instead of wrapping
    void setBoost(bool b) { _boost = b; }
    bool boost() const { return _boost; }

    bool running() const { return _running; }
    uint32_t sampleRate() const { return _rate; }

    // bypass the ring + task: synchronous blocking write, used by the
    // boot chime so a buffering fault cannot hide a working driver
    size_t writeDirect(const int16_t *pcm, size_t samples);

    // diagnostics
    void dumpStats();

private:
    static void taskEntry(void *arg);
    void taskLoop();

    RingbufHandle_t _ring = nullptr;
    TaskHandle_t       _task = nullptr;
    volatile bool      _running = false;
    volatile bool      _taskDone = true;   // task has exited and freed itself
    volatile uint8_t   _volume = 80;
    volatile bool      _boost = false;
    uint32_t           _rate = 22050;
    uint8_t            _channels = 1;
    int16_t           *_scratch = nullptr;   // stereo staging
    size_t             _scratchCap = 0;

    volatile uint32_t  _inBytes = 0;
    volatile uint32_t  _outBytes = 0;
    volatile uint32_t  _errs = 0;
};
