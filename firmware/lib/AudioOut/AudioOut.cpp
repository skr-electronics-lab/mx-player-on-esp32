#include "AudioOut.h"
#include "app_config.h"

#include <driver/i2s.h>
#include <esp_log.h>

#define TAG "AudioOut"

static inline int16_t scale(int16_t s, uint8_t vol, bool boost) {
    int32_t v = s;
    if (boost) v = v * 16 / 10;                 // +4 dB
    if (vol < 100) v = v * (int32_t)vol / 100;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

// =====================================================================
//  16-bit stereo I2S0 output (L=R for mono sources).
//
//  8 DMA buffers x 512 stereo frames (~186 ms at 22050 Hz) balances
//  glitch resistance against seek/pause latency on the MAX98357A.
// =====================================================================
bool AudioOut::begin(uint32_t sampleRate, uint8_t channels) {
    // already running at the right rate - keep the driver and its DMA alive
    if (_running && _rate == (sampleRate ? sampleRate : 22050) &&
        _channels == (channels ? channels : 1)) {
        return true;
    }
    if (_running) end();

    _rate = sampleRate ? sampleRate : 22050;
    _channels = channels ? channels : 1;

    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate = _rate;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
#if defined(BOARD_MINI_ST7735)
    cfg.dma_buf_count = 6;      // 6 x 512 frames ~ 139 ms; lighter on classic ESP32 RAM
#else
    cfg.dma_buf_count = 8;      // 8 x 512 frames ~ 186 ms: less latency and a
#endif
    cfg.dma_buf_len = 512;      // shorter repeat if the ring ever runs dry
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;
    cfg.fixed_mclk = I2S_PIN_NO_CHANGE;

    esp_err_t err = i2s_driver_install(I2S_PORT, &cfg, 0, nullptr);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "i2s_driver_install failed: %d", err);
        return false;
    }

    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = PIN_I2S_BCLK;
    pins.ws_io_num = PIN_I2S_LRC;
    pins.data_out_num = PIN_I2S_DOUT;
    pins.data_in_num = I2S_PIN_NO_CHANGE;
    if (i2s_set_pin(I2S_PORT, &pins) != ESP_OK) {
        ESP_LOGE(TAG, "i2s_set_pin failed");
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }
    i2s_zero_dma_buffer(I2S_PORT);

    _ring = xRingbufferCreate(AUDIO_RING_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (!_ring) {
        ESP_LOGE(TAG, "ring buffer alloc failed");
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }

    if (!_scratch) {
        _scratchCap = 512;                                  // stereo frames
        _scratch = (int16_t *)malloc(_scratchCap * 2 * sizeof(int16_t));
        if (!_scratch) {
            vRingbufferDelete(_ring);
            _ring = nullptr;
            i2s_driver_uninstall(I2S_PORT);
            return false;
        }
    }

    _running = true;
    _taskDone = false;
    if (xTaskCreatePinnedToCore(taskEntry, "audeck", 4096, this, 5, &_task, 1) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        _running = false;
        _taskDone = true;
        vRingbufferDelete(_ring);
        _ring = nullptr;
        i2s_driver_uninstall(I2S_PORT);
        return false;
    }
    ESP_LOGI(TAG, "started %u Hz, src %u ch, 16-bit stereo on I2S0", _rate, _channels);
    return true;
}

void AudioOut::end() {
    if (!_running) {
        if (_ring) { vRingbufferDelete(_ring); _ring = nullptr; }
        return;
    }
    _running = false;

    for (int i = 0; i < 100 && !_taskDone; i++) vTaskDelay(pdMS_TO_TICKS(5));

    _task = nullptr;
    if (_taskDone && _ring) {
        vRingbufferDelete(_ring);
        _ring = nullptr;
    }
    i2s_driver_uninstall(I2S_PORT);
}

size_t AudioOut::write(const int16_t *pcm, size_t samples) {
    if (!_running || !_ring || !_scratch || !pcm || !samples) return 0;

    // The amplifier needs a stereo frame on the I2S bus. Mono sources are
    // widened to L=R here, which is also what the reference radio build does.
    size_t frames = (_channels >= 2) ? samples / 2 : samples;
    size_t done = 0;

    while (done < frames) {
        size_t n = frames - done;
        if (n > _scratchCap) n = _scratchCap;

        for (size_t i = 0; i < n; i++) {
            int16_t v;
            if (_channels >= 2) {
                int32_t mix = ((int32_t)pcm[(done + i) * 2] + (int32_t)pcm[(done + i) * 2 + 1]) / 2;
                v = (int16_t)mix;
            } else {
                v = pcm[done + i];
            }
            v = scale(v, _volume, _boost);
            _scratch[i * 2] = v;
            _scratch[i * 2 + 1] = v;
        }

        if (xRingbufferSend(_ring, _scratch, n * 2 * sizeof(int16_t), 0) != pdTRUE) break;
        _inBytes += n * 2 * sizeof(int16_t);
        done += n;
    }
    return done * 2 * sizeof(int16_t);
}
size_t AudioOut::freeBytes() const {
    if (!_ring) return 0;
    return xRingbufferGetCurFreeSize(_ring);
}

size_t AudioOut::queuedBytes() const {
    if (!_ring) return 0;
    return AUDIO_RING_SIZE - xRingbufferGetCurFreeSize(_ring);
}

void AudioOut::flush() {
    if (!_ring) return;
    size_t len;
    void *item;
    while ((item = xRingbufferReceiveUpTo(_ring, &len, 0, AUDIO_RING_SIZE)) != nullptr) {
        vRingbufferReturnItem(_ring, item);
    }
}

size_t AudioOut::writeDirect(const int16_t *pcm, size_t samples) {
    if (!_running || !_scratch || !pcm || !samples) return 0;

    size_t frames = (_channels >= 2) ? samples / 2 : samples;
    size_t done = 0;
    while (done < frames) {
        size_t n = frames - done;
        if (n > _scratchCap) n = _scratchCap;

        for (size_t i = 0; i < n; i++) {
            int16_t v = (_channels >= 2)
                            ? (int16_t)(((int32_t)pcm[(done + i) * 2] + (int32_t)pcm[(done + i) * 2 + 1]) / 2)
                            : pcm[done + i];
            v = scale(v, _volume, _boost);
            _scratch[i * 2] = v;
            _scratch[i * 2 + 1] = v;
        }

        size_t out = 0;
        esp_err_t e = i2s_write(I2S_PORT, _scratch, n * 2 * sizeof(int16_t), &out, pdMS_TO_TICKS(300));
        if (e != ESP_OK) { _errs++; break; }
        _inBytes += out;
        _outBytes += out;
        done += n;
        if (out == 0) break;
    }
    return done * 2 * sizeof(int16_t);
}
void AudioOut::dumpStats() {
    Serial.printf("audio: in=%u out=%u errs=%u ringfree=%u rate=%u ch=%u run=%d\n",
                  (unsigned)_inBytes, (unsigned)_outBytes, (unsigned)_errs,
                  (unsigned)freeBytes(), (unsigned)_rate, (unsigned)_channels,
                  (int)_running);
}

void AudioOut::setVolume(uint8_t vol) {
    _volume = vol > 100 ? 100 : vol;
}

void AudioOut::taskEntry(void *arg) {
    static_cast<AudioOut *>(arg)->taskLoop();
}

void AudioOut::taskLoop() {
    const size_t chunk = 1024;

    while (_running) {
        size_t len = 0;
        void *item = xRingbufferReceiveUpTo(_ring, &len, pdMS_TO_TICKS(10), chunk);
        if (!item) continue;

        size_t written = 0;
        while (written < len && _running) {
            size_t out = 0;
            esp_err_t e = i2s_write(I2S_PORT, (uint8_t *)item + written, len - written, &out,
                                    pdMS_TO_TICKS(100));
            if (e != ESP_OK || out == 0) { _errs++; break; }
            written += out;
            _outBytes += out;
        }
        vRingbufferReturnItem(_ring, item);
    }
    _taskDone = true;
    vTaskDelete(nullptr);
}
