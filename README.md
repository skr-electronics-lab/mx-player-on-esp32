# MX Player on ESP32

### Pocket Movie Player

A handheld MJPEG video player with sound for the ESP32-S3. It plays standard AVI files from a microSD card on a 2.8-inch 320x240 touchscreen, and includes a browser converter that prepares clips, flashes the board and uploads finished files over USB.

<div align="center">

[![License: CC BY-NC-ND 4.0](https://img.shields.io/badge/License-CC%20BY--NC--ND%204.0-blue.svg)](LICENSE)
[![Hardware: ESP32-S3](https://img.shields.io/badge/Hardware-ESP32--S3-red.svg)](https://www.espressif.com/)
[![Display: ILI9341 320x240](https://img.shields.io/badge/Display-ILI9341%20320x240-purple.svg)](#wiring)
[![Build: PlatformIO](https://img.shields.io/badge/Build-PlatformIO-orange.svg)](https://platformio.org/)
[![Web converter](https://img.shields.io/badge/Web%20converter-Live-3b82f6.svg)](https://skr-electronics-lab.github.io/mx-player-on-esp32/)

<a href="https://ko-fi.com/skrelectronicslab">
  <img src="assets/kofi_button.svg" alt="Support on Ko-fi" height="44">
</a>

![MX Player on ESP32 converter](assets/converter.png)

</div>

---

## Contents

- [Overview](#overview)
- [Features](#features)
- [Hardware](#hardware)
- [Wiring](#wiring)
- [Firmware build](#firmware-build)
- [First run](#first-run)
- [Web converter](#web-converter)
- [Controls](#controls)
- [File format](#file-format)
- [Performance notes](#performance-notes)
- [Project layout](#project-layout)
- [Troubleshooting](#troubleshooting)
- [Repository topics](#repository-topics)
- [Author and support](#author-and-support)
- [License](#license)

---

## Overview

The project has two parts:

1. **Firmware** in `firmware/`: a thumbnail library, a full-screen AVI player with touch controls, gestures, audio and settings.
2. **Web converter** in `web/`: a browser app that trims and converts any video to the player's format, flashes the firmware over Web Serial, and lists, plays, deletes and uploads files on the card.

The converter is hosted at **[skr-electronics-lab.github.io/mx-player-on-esp32](https://skr-electronics-lab.github.io/mx-player-on-esp32/)**. It can also run from the `web/` folder on a local machine.

There is no Wi-Fi in the firmware and no cloud service anywhere. Videos are stored as standard AVI files, not a custom container.

The converter runs entirely in the browser with ffmpeg.wasm. Nothing is uploaded, and no backend processes the video.

---

## Features

### Player

- **Thumbnail library** - first frame, duration, size and resolution for every clip, cached in `.mxplayer/thumbs/` on the card.
- **Full-screen playback** at the clip's frame rate, drawn directly to the panel.
- **Zoom** - FIT, FILL and 1.5x. FILL removes the letterbox bars from non-4:3 sources.
- **Touch controls** - play/pause, previous/next, -10 s/+10 s, seek bar, back to library.
- **Gestures** - left drag adjusts brightness, right drag adjusts volume, horizontal drag seeks.
- **Double tap** - left/right jumps 10 seconds, middle pauses with the controls visible.
- **Debounced touch input** - filters noise on the shared SPI bus.
- **Loop and shuffle**, resume prompt, control lock.
- **Settings pages** - Picture, Sound, Playback and System.
- **Audio boost** up to +4 dB for quiet clips.
- **Scrolling titles** for long filenames.
- **SD hot-plug** - remove or insert the card at any time; the library reloads on its own, no restart.

### Web converter

- **Local conversion** with ffmpeg.wasm; the source file never leaves the computer.
- **Trim and batch** - drag the timeline handles or type In/Out times, convert several files at once.
- **Large sources** - files over 700 MB are decoded and captured at 320x240 for the trimmed range instead of being loaded whole.
- **Output check** - frames are read back from the finished AVI; a blank capture is rejected.
- **Export** - Save AVI for one clip, ZIP for several. Export names are editable.
- **Device link** - one persistent USB connection at 921600 baud: list, play and delete card videos; upload finished AVIs with CRC32 verification.
- **Fast uploads** - with firmware 1.3.0+ the link switches to 2 Mbaud for the transfer when the USB bridge supports it, and falls back to 921600 automatically. The board writes 4-8 KB sector-aligned blocks and shows progress, speed and time left.
- **Browser flashing** - esptool-js writes the bundled firmware images; MD5 verification is always enabled.
- **Stop rendering** - cancels a capture or reloads the ffmpeg worker.

---

## Hardware

| Component | Specification |
|---|---|
| Microcontroller | ESP32-S3 DevKitC-1, 16 MB flash, 8 MB PSRAM (N16R8) |
| Display | 2.8-inch ILI9341, 320x240, SPI |
| Touch | XPT2046 resistive controller, shared SPI bus |
| Audio | MAX98357A I2S mono amplifier |
| Storage | microSD card module, SPI, FAT32 |
| Input | BOOT button (GPIO 0), touchscreen |
| Speaker | 4-8 ohm |
| Power | USB 5 V |

The firmware targets the N16R8 module, but the partition table is 4 MB so the image also boots on smaller modules.

---

## Wiring

| Signal | GPIO |
|---|---|
| TFT CS / DC / RST / BL | 15 / 4 / 5 / 6 |
| TFT SCLK / MOSI / MISO | 18 / 17 / 16 |
| Touch CS / IRQ | 7 / 8 |
| microSD CS | 9 |
| I2S BCLK / LRC / DIN | 39 / 38 / 40 |
| BOOT button | 0 |

The display, touch controller and microSD share one SPI bus with separate chip selects.

![Wiring diagram: ESP32-S3 dev board wired to a 2.8-inch TFT, microSD module, MAX98357A amplifier, speaker and 1000 µF capacitor](web/assets/mx-player-wiring.webp)

**MAX98357A:** connect `VIN` and `SD` to **3.3 V**, not the devkit's 5 V pin. `SD` must be on the same rail as `VIN`; if it is tied low or left floating, the amplifier stays muted without an error.

**microSD:** the firmware mounts the card at **4 MHz**. Higher rates mounted but failed after roughly 30 seconds of playback on the tested wiring. A faster card will not fix a marginal bus.

**Self-tuning card speed (1.3.0+):** if a read fails during playback, the firmware drops the SPI clock one step, remounts and continues the clip from the same position. A step-down that was needed is stored in NVS, so it happens at most once per step. Settings -> Restore defaults clears it. This also makes it safe to try a higher `SD_SPI_HZ` in `app_config.h`: if the bus cannot hold it, the board backs off by itself.

---

## Firmware build

Requirements: PlatformIO with the Espressif 32 platform.

```bash
git clone https://github.com/skr-electronics-lab/mx-player-on-esp32.git
cd mx-player-on-esp32/firmware

pio run
pio run --target upload
pio run --target monitor
```

The serial monitor runs at 921600 baud.

### Mini build: 1.8" ST7735 (ESP32-WROOM-32)

A second platform target drives the 1.8" ST7735 128x160 module and a separate microSD module from a classic ESP32, no PSRAM and no touch. It comes in two builds, one per control style:

```bash
pio run -e mini_st7735 --target upload    # EC11 rotary encoder
pio run -e mini_buttons --target upload   # 3 push buttons
```

| Function | GPIO |
|---|---|
| TFT SCK / SDA / CS / A0 / RESET / LED | 18 / 23 / 22 / 2 / 4 / 32 |
| microSD module SCK / MOSI / MISO / CS | 18 / 23 / 19 / 5 |
| MAX98357A BCLK / LRC / DIN | 14 / 21 / 33 |
| Encoder build: EC11 CLK / DT / SW | 25 / 26 / 27 |
| Buttons build: Up / Down / OK (each to GND) | 25 / 26 / 27 |

- Output profile: **160x128**, 15 fps, Balanced. Pick **1.8" 160×128** in the web converter's Screen setting.
- Encoder: turn to move or change volume, press to select or play, hold for Back/Menu.
- Buttons: Up/Down to move or change volume (hold to repeat), tap OK to select or play, hold OK for Back/Menu.
- The web flasher has both builds; the Encoder / Buttons switch under Wiring picks the diagram and the firmware.
- The 2.8" build is unchanged; `pio run` still targets it.

| Setting | Value |
|---|---|
| Board | `esp32-s3-devkitc-1` |
| Platform | `espressif32@6.7.0` |
| Framework | Arduino |
| Flash | 16 MB, QIO |
| PSRAM | 8 MB, octal |
| Partition table | `partitions.csv`, 4 MB total |
| Application partition | 3 MB |

Measured on the current build: 48% RAM, 23% flash.

The browser flasher uses the prebuilt images in `web/flash/`. They are built from the firmware in this repository; after a firmware change, replace the four images from `firmware/.pio/build/esp32-s3-devkitc-1/` and update the version, sizes and MD5 hashes in `web/flash/manifest.json`.

---

## First run

1. Format the microSD card as FAT32.
2. Copy `.avi` files to the **root** of the card.
3. Insert the card and power the board.
4. The library scans the card and builds thumbnails on first boot. Later boots reuse the cache.
5. Tap a clip to play it. Long press a row to delete it.

The firmware reads AVI headers only, plus the first frame for each thumbnail. It does not index the whole file at boot.

---

## Web converter

### Hosted

Open **[skr-electronics-lab.github.io/mx-player-on-esp32](https://skr-electronics-lab.github.io/mx-player-on-esp32/)** in Chrome, Edge, Brave or Opera on a computer with Web Serial support.

GitHub Pages cannot set custom response headers. The hosted page registers a small service worker (`coi-serviceworker`) that adds the COOP/COEP headers required by the threaded ffmpeg.wasm core. The first load reloads once, then the converter is fully local.

### Local

Serve the folder with any static file server:

```bash
cd web
python -m http.server 8100
```

Open **http://127.0.0.1:8100**. The page registers the COOP/COEP service worker on first load, reloads once, and then runs exactly like the hosted copy. Opening `index.html` from disk does not work.

Use `127.0.0.1`, not `localhost`; the browser stores the serial permission for the exact origin.

### Workflow

1. **Add videos** - drop files anywhere, use the preview button, or use **Add videos** in the queue header.
2. **Trim** - drag the timeline handles or type In/Out times.
3. **Convert** - choose 12, 15, 20, 24 or 30 fps, quality and audio gain.
4. **Save** - one finished clip shows **Save AVI**; two or more show **Download ZIP**.
5. **Send to card** - with the board connected, uploads every finished AVI over USB.

| Control | Values |
|---|---|
| Frame rate | 12 / 15 / 20 / 24 / 30 fps |
| Quality | Crisp / Balanced / Compact |
| Audio | 22050 Hz mono, or mute |
| Gain | -12 to +18 dB |
| Output | MJPEG AVI, 320x240, PCM S16LE |

### Flashing and the card

- **Flash firmware** closes the card connection, writes the four images, resets the board and reconnects.
- **Connect board** opens one serial port at 921600 and keeps it open for listing, playback, deletion and uploads.
- Uploads are verified with CRC32 on the board. The receiving screen shows the filename, progress and result.
- Firmware **1.2.1 or newer** is required for uploads because it acknowledges every 8 KB written, which prevents serial buffer overruns during SD writes.

Close any PlatformIO or Arduino serial monitor before flashing or connecting.

---

## Controls

### Library

| Action | Result |
|---|---|
| Tap a row | Play the clip |
| Long press a row | Delete it after confirmation |
| Sort chip | A-Z, size or date |
| Gear icon | Open settings |

### Player

| Control | Action |
|---|---|
| Tap the video | Freeze the frame and show the controls |
| Play button | Play or pause |
| `-10` / `+10` | Jump 10 seconds |
| Previous / next | Change clip, wrapping at the ends |
| Progress bar | Tap or drag to seek |
| Zoom chip | Cycle FIT, FILL and 1.5x |
| Back arrow | Return to the library |
| BOOT button | Tap to show or hide the controls; hold one second to return to the library |

The overlay only exists while the decoder is paused. A running frame push repaints the entire 320x240 panel, so controls drawn over live video would be erased on the next frame.

### Gestures

| Gesture | Action |
|---|---|
| Drag up/down on the left half | Brightness |
| Drag up/down on the right half | Volume |
| Drag left/right | Seek with a time readout |
| Double tap left / right | -10 s / +10 s |
| Double tap middle | Pause and keep the controls visible |

### Settings

Four pages:

- **Picture** - brightness, control hide timeout.
- **Sound** - volume, +4 dB boost.
- **Playback** - loop, shuffle, screen-off timer, resume prompt.
- **System** - card usage, firmware version, restore defaults.

Settings are stored in NVS under the `mxplayer` namespace.

---

## File format

| Property | Value |
|---|---|
| Container | AVI (RIFF) |
| Video | MJPEG, up to 320x240 |
| Frame size | 96 KB maximum |
| Audio | PCM signed 16-bit little-endian, 22050 Hz mono |
| Frame rate | 12-30 fps |
| Card filesystem | FAT32 |

A three-minute clip at 15 fps and balanced quality is typically 20-30 MB.

---

## Performance notes

- **microSD:** 4 MHz SPI is the stable rate on the tested wiring. 10 and 20 MHz mounted but failed under sustained playback.
- **Frame rate:** 15-20 fps measured on three-minute clips. 24 fps is the recommended ceiling at 4 MHz; 30 fps converts correctly but may drop frames on the device.
- **Panel:** 40 MHz SPI.
- **Audio:** I2S port 0, 16-bit stereo frames, 16 DMA buffers of 512 samples. The audio task writes from a 64 KB ring buffer.
- **Touch:** the XPT2046 shares the display bus, so samples are debounced before they can pause playback.

---

## Project layout

```text
mx-player-on-esp32/
  firmware/
    include/
      app_config.h        pins, limits, version
      theme.h             palette and geometry
      lv_conf.h           LVGL configuration
    lib/
      AviPlayer/          AVI demuxer, MJPEG decode, frame pacing, zoom
      AviThumb/           header probe, thumbnail cache
      AudioOut/           I2S PCM output and ring buffer
      Uplink/             USB upload receiver, link speed, SD presence probe
    src/
      main.cpp            library, settings and player UI
    platformio.ini
    partitions.csv
  web/
    index.html            converter page
    styles.css            layout and theme
    app.js                queue, trim, ffmpeg, ZIP, esptool, device link
    zip.js                store-only ZIP writer
    coi-serviceworker.min.js
    flash/                prebuilt images for the browser flasher
    assets/               wiring diagram shown on the page
    vendor/               ffmpeg.wasm, esptool-js, crypto-js
  assets/                 README images
  .github/workflows/
    pages.yml             deploys web/ to GitHub Pages
  README.md
  LICENSE
```

---

## Troubleshooting

| Symptom | Check |
|---|---|
| `No SD card` | FAT32 card, CS on GPIO 9, MISO on GPIO 16 |
| `not an AVI file` | File must be RIFF/AVI, not an MP4 renamed to .avi |
| `unsupported frame size` | Reconvert to 320x240 or smaller |
| No sound | MAX98357A `VIN` and `SD` both on 3.3 V; speaker on SPK+ / SPK- |
| Wrong colours | `RGB565_BIG_ENDIAN` / `RGB565_LITTLE_ENDIAN` in `AviPlayer.cpp` |
| Choppy playback | Lower quality or frame rate; keep the card at 4 MHz |
| Touch pauses by itself | Check the touch debounce in `readTouch()`; verify the shared SPI wiring |
| Upload stops partway | Flash firmware 1.2.1; it adds 8 KB acknowledgements and a timeout |
| Port busy | Close PlatformIO, Arduino or any other serial monitor |
| Hosted converter stalls | Reload once so the COOP/COEP service worker can take control |
| Local converter will not start | Serve `web/` over HTTP; do not open `index.html` directly |
| Flash cannot sync | Hold BOOT while clicking Flash firmware |

---

## Repository topics

```text
esp32, esp32-s3, video-player, mjpeg, avi, ili9341, xpt2046, lvgl,
platformio, ffmpeg-wasm, web-serial, esptool, embedded, handheld,
microsd, max98357a, cpp
```

---

## Author and support

Designed and developed by **Raihan (SK Raihan)**.

- **Organization:** SKR Electronics Lab / SKR Projects Hub
- **Website:** [skrelectronicslab.com](https://skrelectronicslab.com)
- **GitHub:** [skr-electronics-lab](https://github.com/skr-electronics-lab)
- **YouTube:** [@skr_electronics_lab](https://youtube.com/@skr_electronics_lab)
- **Instagram:** [@skr_electronics_lab](https://instagram.com/skr_electronics_lab)
- **X (Twitter):** [@skrelectronics](https://twitter.com/skrelectronics)
- **Email:** `skrelectronicslab@gmail.com`

If this project is useful and you want to support ongoing development:

<div align="center">

[![Support on Ko-fi](assets/kofi_button.svg)](https://ko-fi.com/skrelectronicslab)

</div>

---

## License

This project is published under the [Creative Commons Attribution-NonCommercial-NoDerivatives 4.0 International License (CC BY-NC-ND 4.0)](LICENSE).

- **Personal and educational use:** free to build, flash and operate.
- **Attribution:** credit SK Raihan (SKR Electronics Lab) and link to the original repository.
- **Non-commercial:** no commercial manufacturing, paid kits or monetization without written permission.
- **No rebranding:** modified versions may not be distributed as an original project.

MX Player is a trademark of its respective owner. This project is not affiliated with, endorsed by or sponsored by MX Player. The interface is inspired by the MX Player dark theme.

---

## Credits

- [LVGL](https://lvgl.io/) for the UI toolkit.
- [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) for the display driver.
- [JPEGDEC](https://github.com/bitbank2/JPEGDEC) for MJPEG decoding.
- [XPT2046_Touchscreen](https://github.com/PaulStoffregen/XPT2046_Touchscreen) for touch input.
- [ffmpeg.wasm](https://ffmpegwasm.netlify.app/) for in-browser conversion.
- [esptool-js](https://github.com/espressif/esptool-js) for browser flashing.
- [coi-serviceworker](https://github.com/gzuidhof/coi-serviceworker) for COOP/COEP headers on GitHub Pages.
