#pragma once
#include <Arduino.h>
#include <SD.h>

// =====================================================================
//  Uplink - USB serial file upload + link speed negotiation
//
//  Protocol (line based, unchanged for old converters):
//    put <size> <crc32> <name>   ->  READY <size> <window>
//    <size raw bytes>            ->  P <bytes written>   (every block)
//                                ->  OK put <size> <name> | ERR <why>
//    baud <rate>                 ->  OK baud <rate>, then switch
//    ping                        ->  PONG (confirms a new baud rate)
//    last                        ->  LAST <result of the last put>
//
//  While data is missing, the last "P" is repeated every 400 ms, so an
//  ack line garbled on a fast link cannot leave both sides waiting.
//
//  Bytes are collected into one sector-aligned block and written to the
//  card in a single call, so FatFs issues multi-sector writes instead of
//  hundreds of tiny partial-sector updates. "P" is only sent once a block
//  is on the card, so the browser can keep `window` bytes in flight
//  without ever overrunning the UART RX buffer.
// =====================================================================
class Uplink {
public:
    using OpenFn     = void (*)(const String &name, uint32_t total);
    using ProgressFn = void (*)(uint32_t got, uint32_t total, uint32_t bytesPerSec);
    using DoneFn     = void (*)(bool ok, const char *msg, const String &name, uint32_t size);

    // blockSize: card write unit (multiple of 512). window: bytes the host
    // may keep un-acknowledged; must stay below the UART RX buffer size.
    void configure(size_t blockSize, size_t window, OpenFn o, ProgressFn p, DoneFn d);

    // Start an upload. freeBytes = space left on the card. Prints READY/ERR.
    bool start(uint32_t size, uint32_t crc, String name, uint64_t freeBytes);
    bool active() const { return _left > 0; }
    void service();                 // call every loop pass while active()

    // Link speed. Returns true when the line was a link command.
    bool handleCommand(const String &cmd);
    void tick();                    // reverts an unconfirmed / idle fast baud
    void noteRx() { _lastRxMs = millis(); }

    static const uint32_t DEFAULT_BAUD = 921600;

private:
    void fail(const char *err, const char *msg);
    bool flushBlock();
    void releaseBlock();
    void setBaud(uint32_t b);

    File     _file;
    String   _name;
    uint8_t *_blk = nullptr;
    size_t   _blkSize = 4096, _blkFill = 0, _window = 12288;
    uint32_t _left = 0, _total = 0, _written = 0, _crc = 0, _want = 0;
    uint32_t _lastRx = 0, _startMs = 0, _lastUiMs = 0, _lastAckMs = 0;
    String   _result = "none";

    OpenFn     _onOpen = nullptr;
    ProgressFn _onProgress = nullptr;
    DoneFn     _onDone = nullptr;

    uint32_t _baud = DEFAULT_BAUD;
    uint32_t _baudConfirmBy = 0;    // 0 = confirmed / default
    uint32_t _lastRxMs = 0;
};

// Cheap "is the card still there" probe: one raw sector read. Only valid
// while a card is mounted.
bool sdCardResponds();
