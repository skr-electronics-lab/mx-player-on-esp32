#include "Uplink.h"

static uint32_t crc32Update(uint32_t crc, const uint8_t *p, size_t n) {
    // 16-entry nibble table in flash: zero RAM, fast enough for 300 KB/s.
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

bool sdCardResponds() {
    uint8_t sec[512];
    return SD.readRAW(sec, 0);
}

void Uplink::configure(size_t blockSize, size_t window, OpenFn o, ProgressFn p, DoneFn d) {
    if (blockSize < 512) blockSize = 512;
    _blkSize = blockSize - (blockSize % 512);
    _window = window;
    _onOpen = o;
    _onProgress = p;
    _onDone = d;
}

void Uplink::releaseBlock() {
    if (_blk) { free(_blk); _blk = nullptr; }
    _blkFill = 0;
}

void Uplink::fail(const char *err, const char *msg) {
    if (_file) _file.close();
    if (_name.length()) SD.remove(("/" + _name).c_str());
    String name = _name;
    uint32_t total = _total;
    _left = 0;
    _name = "";
    releaseBlock();
    _result = String("ERR ") + err;
    Serial.printf("ERR %s\n", err);
    if (_onDone) _onDone(false, msg, name, total);
}

bool Uplink::start(uint32_t size, uint32_t crc, String name, uint64_t freeBytes) {
    if (_left) { Serial.println("ERR busy"); return false; }
    if (!size) { Serial.println("ERR size"); return false; }

    name.trim();
    name.replace("/", "_");
    name.replace("\\", "_");
    name.replace("\t", " ");
    if (!name.length()) name = "upload";
    String lower = name;
    lower.toLowerCase();
    if (!lower.endsWith(".avi")) name += ".avi";

    if ((uint64_t)size + 65536ULL > freeBytes) { Serial.println("ERR space"); return false; }

    _blk = (uint8_t *)malloc(_blkSize);
    if (!_blk) { Serial.println("ERR memory"); return false; }
    _blkFill = 0;

    String path = "/" + name;
    if (SD.exists(path.c_str())) SD.remove(path.c_str());
    _file = SD.open(path.c_str(), FILE_WRITE);
    if (!_file) { releaseBlock(); Serial.println("ERR open"); return false; }

    _name = name;
    _total = size;
    _left = size;
    _written = 0;
    _crc = 0;
    _want = crc;
    _lastRx = millis();
    _startMs = _lastRx;
    _lastUiMs = 0;
    _lastAckMs = _lastRx;
    _result = "busy";
    if (_onOpen) _onOpen(name, size);
    Serial.printf("READY %u %u\n", (unsigned)size, (unsigned)_window);
    return true;
}

bool Uplink::flushBlock() {
    if (!_blkFill) return true;
    size_t w = _file.write(_blk, _blkFill);
    if (w != _blkFill) return false;
    _written += _blkFill;
    _blkFill = 0;
    _lastAckMs = millis();
    Serial.printf("P %u\n", (unsigned)_written);
    return true;
}

void Uplink::service() {
    if (!_left) return;

    if (millis() - _lastRx > 8000) { fail("timeout", "Timed out"); return; }

    // Nothing arriving: the host may be waiting on an ack it never got
    // (a garbled line at 2 Mbaud). Say again how far the card is.
    {
        uint32_t now = millis();
        if (now - _lastRx > 400 && now - _lastAckMs > 400) {
            _lastAckMs = now;
            Serial.printf("\nP %u\n", (unsigned)_written);
        }
    }

    // Drain the RX buffer straight into the block; write whenever it fills.
    for (int pass = 0; pass < 64 && _left; pass++) {
        size_t avail = Serial.available();
        if (!avail) break;
        size_t room = _blkSize - _blkFill;
        size_t want = avail < _left ? avail : _left;
        if (want > room) want = room;
        size_t n = Serial.read(_blk + _blkFill, want);
        if (!n) break;

        _crc = crc32Update(_crc, _blk + _blkFill, n);
        _blkFill += n;
        _left -= n;
        _lastRx = millis();
        _lastRxMs = _lastRx;

        if (_blkFill == _blkSize || _left == 0) {
            if (!flushBlock()) { fail("write", "Write failed"); return; }
        }
    }

    uint32_t now = millis();
    if (_onProgress && (now - _lastUiMs >= 150 || _left == 0)) {
        _lastUiMs = now;
        uint32_t got = _total - _left;
        uint32_t el = now - _startMs;
        uint32_t bps = el > 200 ? (uint32_t)((uint64_t)got * 1000 / el) : 0;
        _onProgress(got, _total, bps);
    }

    if (_left == 0) {
        _file.close();
        releaseBlock();
        String name = _name;
        _name = "";
        if (_crc != _want) {
            SD.remove(("/" + name).c_str());
            _result = "ERR crc";
            Serial.println("ERR crc");
            if (_onDone) _onDone(false, "Bad checksum", name, _total);
            return;
        }
        uint32_t el = millis() - _startMs;
        _result = "OK put " + String((unsigned)_total) + " " + name;
        Serial.printf("\nOK put %u %s\n", (unsigned)_total, name.c_str());
        Serial.printf("upload: %u bytes in %u ms (%u KB/s)\n", (unsigned)_total, (unsigned)el,
                      (unsigned)(el ? (uint64_t)_total * 1000 / el / 1024 : 0));
        if (_onDone) _onDone(true, nullptr, name, _total);
    }
}

// ---------------------------------------------------------------------
//  link speed
// ---------------------------------------------------------------------
void Uplink::setBaud(uint32_t b) {
    Serial.flush();
    delay(4);
    Serial.updateBaudRate(b);
    _baud = b;
    while (Serial.available()) Serial.read();   // drop framing garbage
}

bool Uplink::handleCommand(const String &cmd) {
    // Only a clean text line counts as activity. Bytes sent at the wrong
    // baud arrive as garbage and must not keep a fast link alive, or a page
    // reconnecting at 921600 could never reach the board again.
    bool clean = cmd.length() > 0;
    for (size_t i = 0; i < cmd.length() && clean; i++) {
        char c = cmd[i];
        if (c < 0x20 || c > 0x7e) clean = false;
    }
    if (clean) _lastRxMs = millis();
    if (cmd.startsWith("baud ")) {
        uint32_t b = (uint32_t)cmd.substring(5).toInt();
        if (b < 115200 || b > 3000000) { Serial.println("ERR baud"); return true; }
        Serial.printf("OK baud %u\n", (unsigned)b);
        setBaud(b);
        // A new rate must be confirmed with "ping" within 3 s, otherwise the
        // host could not open it (bridge chip limit) and we fall back.
        _baudConfirmBy = (b == DEFAULT_BAUD) ? 0 : millis() + 3000;
        return true;
    }
    if (cmd == "last" || cmd.endsWith("last")) {
        Serial.printf("\nLAST %s\n", _result.c_str());
        return true;
    }
    if (cmd == "ping" || cmd.endsWith("ping")) {
        _baudConfirmBy = 0;
        Serial.printf("PONG %u\n", (unsigned)_baud);
        return true;
    }
    return false;
}

void Uplink::tick() {
    if (_baud == DEFAULT_BAUD || _left) return;
    uint32_t now = millis();
    bool unconfirmed = _baudConfirmBy && (int32_t)(now - _baudConfirmBy) >= 0;
    bool idle = !_baudConfirmBy && (now - _lastRxMs) > 20000;
    if (unconfirmed || idle) {
        _baudConfirmBy = 0;
        setBaud(DEFAULT_BAUD);
        Serial.printf("link: back to %u baud\n", (unsigned)DEFAULT_BAUD);
    }
}
