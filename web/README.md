# MX Player on ESP32 - Web converter

Browser converter for the handheld. It trims and converts video to the player's
AVI format, flashes the firmware over Web Serial, and manages the files on the
microSD card. Everything runs in the browser; nothing is uploaded.

Part of [MX Player on ESP32](../README.md).

---

## Hosted

Open **[skr-electronics-lab.github.io/mx-player-on-esp32](https://skr-electronics-lab.github.io/mx-player-on-esp32/)** in Chrome, Edge, Brave or Opera on a computer.

GitHub Pages cannot set custom response headers. The page registers
`coi-serviceworker.min.js`, which adds the COOP/COEP headers needed by the
threaded ffmpeg.wasm core. The first load reloads once, then conversion and
Web Serial work normally.

---

## Local

Serve the folder with any static file server:

```bash
cd web
python -m http.server 8100
```

Open **http://127.0.0.1:8100**.

Use `127.0.0.1`, not `localhost`; the browser stores the serial permission for
the exact origin. The page registers its COOP/COEP service worker on first
load and reloads once, so local behavior matches the hosted copy. `file://`
will not work.

---

## Workflow

1. **Add videos** - drag files anywhere, click the preview, or use **Add videos**
   in the queue header. Several files can be queued at once.
2. **Trim** - drag either timeline handle, or type `In` / `Out` below the player.
   Times accept `1:23` or seconds.
3. **Convert** - select frame rate, quality and gain, then **Convert**.
4. **Save** - one finished clip shows **Save AVI**; two or more show the ZIP name
   field and **Download ZIP**. Per-row save buttons are also available.
5. **Send to card** - with the board connected, uploads every finished AVI over
   the same USB connection.

Nothing downloads automatically.

---

## Output settings

| Control | Values |
|---|---|
| Frame rate | 12 / 15 / 20 / 24 / 30 fps |
| Quality | Crisp / Balanced / Compact |
| Audio | 22050 Hz mono, or mute |
| Gain | -12 to +18 dB |
| Container | AVI (RIFF) |
| Video | MJPEG, 320x240 |
| Audio | PCM signed 16-bit, 22050 Hz mono |

**24 fps** is the recommended ceiling for the tested 4 MHz card wiring. 30 fps
converts correctly but may drop frames on the device.

### Large files

Files over 700 MB are decoded by the browser and captured at 320x240 for the
trimmed range, then encoded. The whole source is never loaded into memory, so a
short trim of a multi-gigabyte 4K file works. This path runs in real time and is
slower than the normal ffmpeg.wasm conversion.

### Stop rendering

Cancels an active capture or terminates and reloads the ffmpeg worker. The
queue is left ready to convert again.

### Output check

After encoding, frames are read back from the AVI. A blank capture is rejected
instead of being saved or uploaded, and the first good frame becomes the row
thumbnail.

---

## Device link

The Card panel keeps one serial connection open at 921600 baud.

| Action | Result |
|---|---|
| Connect board | Opens the port and lists the card |
| Refresh | Re-reads the card |
| Play | Starts a clip on the handheld |
| Delete | Removes a file from the card |
| Send to card | Uploads finished AVIs with CRC32 verification |

Firmware **1.2.1 or newer** is required for uploads. It acknowledges every 8 KB
written, which prevents the browser from overrunning the board's serial buffer
while the card is being written.

Close PlatformIO, Arduino or any other serial monitor before connecting.

---

## Flashing

1. Close any serial monitor holding the port.
2. Click **Flash firmware** in the Device panel.
3. Select the board's port when the browser asks.
4. If sync fails, hold **BOOT** while clicking **Flash firmware**.

Flashing closes the card connection because esptool needs the port. The
converter reconnects and refreshes the card list afterwards.

MD5 verification of every written image is always enabled.

Tick **Erase before flashing** to wipe the whole flash chip first. This resets
saved settings; videos on the SD card stay. It is off by default and unticks
itself after a successful flash.

---

## Firmware images

`flash/` contains the four images the flasher writes:

| File | Offset |
|---|---|
| `bootloader.bin` | `0x0` |
| `partitions.bin` | `0x8000` |
| `otadata.bin` | `0xe000` |
| `firmware.bin` | `0x10000` |

After building the firmware in `../firmware`, replace these images from
`../firmware/.pio/build/esp32-s3-devkitc-1/` and update `manifest.json` with the
new version, sizes and MD5 hashes shown next to the Flash button.

---

## Local data

The converter stores frame rate, quality, audio, gain and the ZIP name in
`localStorage`. No video data is stored.

The page is fully client-side. There is no analytics, no CDN and no network
request after the page loads; the ffmpeg core and esptool bundle are vendored in
`vendor/`.

---

## Troubleshooting

| Symptom | Check |
|---|---|
| Hosted converter stalls on load | Reload once so the COOP/COEP service worker can take control |
| Converter will not start locally | Serve `web/` over HTTP; `file://` does not work |
| Web Serial unavailable | Use Chrome or Edge on HTTPS or `http://127.0.0.1:8100` |
| Port busy | Close other serial monitors |
| Board not detected | Use a USB data cable, not a charge-only cable |
| Flash sync fails | Hold BOOT while clicking Flash firmware |
| Upload stops partway | Flash firmware 1.2.1 or newer |
| Send to card disabled | Connect the board and make sure firmware 1.2.1 is running |
| Blank output rejected | The trim range has no decodable frames; adjust In/Out |

---

## Layout

```text
web/
  index.html              page structure
  styles.css              theme and layout
  app.js                  queue, trim, ffmpeg, ZIP, esptool, device link
  zip.js                  store-only ZIP writer
  coi-serviceworker.min.js
  flash/                  prebuilt images for the browser flasher
  assets/                 wiring diagram used by the page
  vendor/                 ffmpeg core, esptool bundle, crypto-js
```

---

## License

Part of MX Player on ESP32, published under
[CC BY-NC-ND 4.0](../LICENSE). Not affiliated with MX Player.
