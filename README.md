# MX Player on ESP32

### Pocket movie player for two boards

A handheld MJPEG video player with sound, built on an ESP32. It plays standard AVI files from a microSD card and comes in two builds:

- **2.8" build:** ESP32-S3, 320x240 ILI9341 touchscreen.
- **1.8" build:** classic ESP32, 160x128 ST7735 screen, controlled with a rotary encoder or three push buttons.

A browser converter prepares the clips, flashes the board and uploads finished videos over USB. No app to install, no cloud, no Wi-Fi.

<div align="center">

[![License: CC BY-NC-ND 4.0](https://img.shields.io/badge/License-CC%20BY--NC--ND%204.0-blue.svg)](LICENSE)
[![Firmware 1.3.0](https://img.shields.io/badge/Firmware-1.3.0-2ea44f.svg)](#firmware-build)
[![ESP32-S3 | ESP32](https://img.shields.io/badge/Hardware-ESP32--S3%20%7C%20ESP32-red.svg)](#hardware)
[![Displays](https://img.shields.io/badge/Display-ILI9341%202.8%22%20%7C%20ST7735%201.8%22-purple.svg)](#wiring)
[![Build: PlatformIO](https://img.shields.io/badge/Build-PlatformIO-orange.svg)](https://platformio.org/)
[![Web converter](https://img.shields.io/badge/Web%20converter-Live-3b82f6.svg)](https://skr-electronics-lab.github.io/mx-player-on-esp32/)

<a href="https://ko-fi.com/skrelectronicslab">
  <img src="assets/kofi_button.svg" alt="Support on Ko-fi" height="44">
</a>

<br><br>

<img src="assets/mx-player-2-8-inch-breadboard.webp" alt="2.8-inch build: ESP32-S3 on a breadboard playing a cartoon on a 2.8-inch ILI9341 touchscreen, with microSD module, MAX98357A amplifier and speaker" width="62%">
<img src="assets/mx-player-1-8-inch-breadboard.webp" alt="1.8-inch build: classic ESP32 on a breadboard with a 1.8-inch ST7735 screen showing the player controls, rotary encoder, microSD module, MAX98357A amplifier and speaker" width="21.5%">

<sub>Left: 2.8" ESP32-S3 touch build. Right: 1.8" ESP32 build with the rotary encoder.</sub>

</div>

---

## Contents

- [Overview](#overview)
- [Which build?](#which-build)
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

1. **Firmware** in `firmware/`: a thumbnail library, a full-screen AVI player, audio, settings, SD hot-plug and a USB upload receiver. One code base, three PlatformIO targets (2.8" touch, 1.8" encoder, 1.8" buttons).
2. **Web converter** in `web/`: a browser app that crops, trims and converts any video to the player's format, flashes the firmware over Web Serial, and lists, plays, deletes and uploads files on the card.

The converter is hosted at **[skr-electronics-lab.github.io/mx-player-on-esp32](https://skr-electronics-lab.github.io/mx-player-on-esp32/)**. It can also run from the `web/` folder on a local machine.

![MX Player web converter: output settings for the 1.8-inch screen on the left, clip preview with trim bar in the middle, connected 1.8-inch ESP32 board with firmware list, microSD files and wiring diagram on the right](assets/converter.webp)

Everything runs locally. The converter uses ffmpeg.wasm in the browser, so the video never leaves the computer and no server processes it. Videos are stored as standard AVI files, not a custom container.

---

## Which build?

| | 2.8" build | 1.8" build |
|---|---|---|
| Board | ESP32-S3 DevKitC-1 (N16R8) | Classic ESP32 DevKit (ESP32-WROOM-32) |
| Screen | 2.8" ILI9341, 320x240 | 1.8" ST7735, 160x128 |
| Control | Touchscreen + BOOT button | EC11 rotary encoder **or** 3 push buttons |
| Video | 320x240, up to 96 KB per frame | 160x128, up to 28 KB per frame |
| PlatformIO target | `esp32-s3-devkitc-1` | `mini_st7735` (encoder), `mini_buttons` (buttons) |
| Converter setting | Display: **2.8" 320x240** | Display: **1.8" 160x128** |

Both builds share the same card format, settings layout, upload protocol and web converter. The converter detects which board is connected and picks the matching firmware.

---

## Features

### Player (both builds)

- **Thumbnail library:** first frame, duration, size and resolution for every clip, cached on the card.
- **Full-screen playback** at the clip's frame rate, with 22050 Hz mono audio.
- **Zoom:** FIT, FILL and 1.5x. FILL removes the letterbox bars from non-matching sources.
- **Loop and shuffle**, resume prompt, sort by A-Z, size or date.
- **Settings pages:** Picture, Sound, Playback and System, stored in NVS.
- **Audio boost** up to +4 dB for quiet clips.
- **SD hot-plug:** remove or insert the card at any time; the library reloads on its own, no restart.
- **Self-tuning card speed:** if a read fails, the board drops the SPI clock one step, remounts and continues from the same position.
- **USB uploads** straight to the card, with a receiving screen that shows the filename, progress, speed and result.

### 2.8" touch build

- **Touch controls:** play/pause, previous/next, -10 s/+10 s, seek bar, back to library.
- **Gestures:** left drag for brightness, right drag for volume, horizontal drag to seek.
- **Double tap:** left/right jumps 10 seconds, middle pauses with the controls visible.
- **Debounced touch input** that filters noise on the shared SPI bus.
- **Scrolling titles** for long filenames, control lock.

### 1.8" build

- **Two control styles** from one code base: EC11 rotary encoder, or Up / Down / OK push buttons with hold-to-repeat.
- **Side control column** in the player: back, previous, play/pause, seek, next and zoom, with the elapsed and remaining time.
- **Rotate 180:** flips the picture for the way your board is mounted. Off by default; change it in Settings -> Pic.
- **Full-width menus** and on-screen hints in the footer for the current control style.

### Web converter

- **Local conversion** with ffmpeg.wasm; the source file never leaves the computer.
- **Display profiles:** 2.8" 320x240 or 1.8" 160x128, with the right frame budget for each board.
- **Smart framing:** Auto crop fills the screen, Fit keeps the whole picture. Drag the preview to reframe, scroll to zoom, double-click to reset.
- **Black bar removal:** letterbox and pillarbox bars are detected per clip and cropped away, or kept if you prefer.
- **Trim and batch:** drag the timeline handles or type In/Out times, convert several files at once.
- **Frame rate, quality, audio:** 12-30 fps, Crisp / Balanced / Compact, 22050 Hz mono or mute, -12 to +18 dB gain.
- **Large sources:** files over 700 MB are decoded only for the trimmed range instead of being loaded whole.
- **Output check:** frames are read back from the finished AVI; a blank capture is rejected.
- **Export:** Save AVI for one clip, ZIP for several. Export names are editable.
- **Device panel:** firmware versions for all three builds, chip, flash size, card space, and the card's video list with play and delete.
- **Fast, verified uploads:** every file is CRC32-checked by the board. The link switches to 2 Mbaud for transfers when the USB bridge supports it; if a transfer fails at that speed, the page retries it at 921600 and remembers that for the board.
- **Browser flashing:** esptool-js writes the bundled images with MD5 verification. The board type is detected automatically.
- **Wiring diagrams** for every build, right next to the device panel.

---

## Hardware

### 2.8" build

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

### 1.8" build

| Component | Specification |
|---|---|
| Microcontroller | ESP32 DevKit with ESP32-WROOM-32, 4 MB flash, no PSRAM needed |
| Display | 1.8-inch ST7735, 160x128, SPI |
| Audio | MAX98357A I2S mono amplifier |
| Storage | separate microSD card module, SPI, FAT32 |
| Input | EC11 rotary encoder module, **or** 3 push buttons |
| Speaker | 4-8 ohm |
| Power | USB 5 V |

---

## Wiring

### 2.8" build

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

### 1.8" build

| Function | GPIO |
|---|---|
| TFT SCK / SDA / CS / A0 / RESET / LED | 18 / 23 / 22 / 2 / 4 / 32 |
| microSD module SCK / MOSI / MISO / CS | 18 / 23 / 19 / 5 |
| MAX98357A BCLK / LRC / DIN | 14 / 21 / 33 |
| Encoder build: EC11 CLK / DT / SW | 25 / 26 / 27 |
| Buttons build: Up / Down / OK (each to GND) | 25 / 26 / 27 |

The screen and the microSD module share one SPI bus. Use a separate microSD module; the SD slot on the back of some ST7735 boards is not used.

<table>
<tr>
<td width="50%" align="center"><b>Push buttons</b> (<code>mini_buttons</code>)</td>
<td width="50%" align="center"><b>Rotary encoder</b> (<code>mini_st7735</code>)</td>
</tr>
<tr>
<td><img src="web/assets/mx-player-mini-wiring-buttons.webp" alt="Wiring diagram: classic ESP32 with a 1.8-inch ST7735 screen, microSD module, MAX98357A amplifier, speaker and three push buttons on GPIO 25, 26 and 27"></td>
<td><img src="web/assets/mx-player-mini-wiring-encoder.webp" alt="Wiring diagram: classic ESP32 with a 1.8-inch ST7735 screen, microSD module, MAX98357A amplifier, speaker and an EC11 rotary encoder on GPIO 25, 26 and 27"></td>
</tr>
</table>

### Notes for both builds

**MAX98357A:** connect `VIN` and `SD` to **3.3 V**, not the devkit's 5 V pin. `SD` must be on the same rail as `VIN`; if it is tied low or left floating, the amplifier stays muted without an error.

**microSD:** the 2.8" build mounts the card at **4 MHz**, the 1.8" build at **2.5 MHz**. Higher rates mounted but failed after a while of playback on the tested wiring. A faster card will not fix a marginal bus.

**Self-tuning card speed:** if a read fails during playback, the firmware drops the SPI clock one step, remounts and continues the clip from the same position. A step-down that was needed is stored in NVS, so it happens at most once per step. Settings -> Restore defaults clears it. This also makes it safe to try a higher `SD_SPI_HZ` in `app_config.h`: if the bus cannot hold it, the board backs off by itself.

---

## Firmware build

The easiest way is the **browser flasher** in the [web converter](https://skr-electronics-lab.github.io/mx-player-on-esp32/): connect the board, check that the right build is selected under Firmware, and click **Flash firmware**. No toolchain needed.

To build it yourself you need PlatformIO with the Espressif 32 platform.

```bash
git clone https://github.com/skr-electronics-lab/mx-player-on-esp32.git
cd mx-player-on-esp32/firmware

pio run -e esp32-s3-devkitc-1 --target upload   # 2.8" ESP32-S3 touch
pio run -e mini_st7735 --target upload          # 1.8" ESP32, rotary encoder
pio run -e mini_buttons --target upload         # 1.8" ESP32, 3 push buttons

pio device monitor -b 921600
```

`pio run` with no `-e` builds all three. The serial monitor runs at 921600 baud.

| Setting | 2.8" build | 1.8" builds |
|---|---|---|
| Board | `esp32-s3-devkitc-1` | `esp32dev` |
| Platform | `espressif32@6.7.0` (Arduino core 2.0.16) | same |
| Flash | 16 MB, QIO | 4 MB |
| PSRAM | 8 MB, octal | not used |
| Partition table | `partitions.csv`, 4 MB total, 3 MB app | same |
| Source | `src/main.cpp` | `src/main_mini.cpp` |

### Updating the browser flasher images

The flasher uses the prebuilt images in `web/flash/` (2.8"), `web/flash/mini/` (1.8" encoder) and `web/flash/mini-buttons/` (1.8" buttons). After a firmware change, copy `bootloader.bin`, `partitions.bin` and `firmware.bin` from `firmware/.pio/build/<env>/` into the matching folder and update the version, sizes and MD5 hashes in its `manifest.json`.

---

## First run

1. Format the microSD card as FAT32.
2. Copy `.avi` files to the **root** of the card.
3. Insert the card and power the board.
4. The library scans the card and builds thumbnails on first boot. Later boots reuse the cache.
5. Pick a clip to play it: tap it on the 2.8" build, select it with the encoder or OK button on the 1.8" build.

You can also skip the card reader: connect the board to the web converter and use **Send to card**.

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
3. **Pick the display** - 2.8" 320x240 or 1.8" 160x128. With a board connected this follows the board.
4. **Frame it** - Auto crop or Fit, remove or keep black bars, drag the preview to reframe and scroll to zoom.
5. **Convert** - choose 12, 15, 20, 24 or 30 fps, quality and audio gain. The frame budget meter shows the size per frame against the board's limit.
6. **Save** - one finished clip shows **Save AVI**; two or more show **Download ZIP**.
7. **Send to card** - with the board connected, uploads every finished AVI over USB.

| Control | Values |
|---|---|
| Display | 2.8" 320x240 / 1.8" 160x128 |
| Framing | Auto crop / Fit, drag to reframe, scroll to zoom |
| Black bars | Remove / Keep |
| Frame rate | 12 / 15 / 20 / 24 / 30 fps |
| Quality | Crisp / Balanced / Compact |
| Audio | 22050 Hz mono, or mute |
| Gain | -12 to +18 dB |
| Output | MJPEG AVI at the display size, PCM S16LE |

### Flashing and the card

- **Connect board** opens one serial port at 921600 and keeps it open for listing, playback, deletion and uploads. The page reads the chip and firmware and selects the matching build (2.8", 1.8" encoder or 1.8" buttons).
- **Flash firmware** closes the card connection, writes the four images for the selected build, resets the board and reconnects.
- **Erase before flashing** (off by default) wipes the whole flash chip first. Use it for a clean start or when old settings cause trouble: saved settings go back to defaults. Videos on the SD card are not touched.
- **Uploads** run at 2 Mbaud when the USB bridge supports it, and at 921600 otherwise. Every file is verified with CRC32 on the board, and the board's screen shows the filename, progress, speed and result.
- Firmware **1.3.0** is recommended. Older firmware still accepts uploads at 921600.

Close any PlatformIO or Arduino serial monitor before flashing or connecting.

---

## Controls

### 2.8" build: library

| Action | Result |
|---|---|
| Tap a row | Play the clip |
| Long press a row | Delete it after confirmation |
| Sort chip | A-Z, size or date |
| Gear icon | Open settings |

### 2.8" build: player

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

### 2.8" build: gestures

| Gesture | Action |
|---|---|
| Drag up/down on the left half | Brightness |
| Drag up/down on the right half | Volume |
| Drag left/right | Seek with a time readout |
| Double tap left / right | -10 s / +10 s |
| Double tap middle | Pause and keep the controls visible |

### 1.8" build

| Action | Encoder build | Buttons build |
|---|---|---|
| Move, change a value, volume | Turn | Up / Down (hold to repeat) |
| Select, play, pause | Press | Tap OK |
| Back, menu, exit | Hold (about half a second) | Hold OK |

The footer at the bottom of each screen shows the controls for the current screen.

### Settings

Four pages, stored in NVS under the `mxplayer` namespace:

| Page | 2.8" build | 1.8" build |
|---|---|---|
| Picture | Brightness, control hide timeout | Brightness, hide bar, zoom, hints, **Rotate 180** |
| Sound | Volume, +4 dB boost | Volume, +4 dB boost, audio test |
| Playback | Loop, shuffle, screen-off timer, resume prompt | Loop, shuffle, resume prompt, screen off |
| System | Card usage, firmware version, restore defaults | SD free, version, free RAM, restore defaults |

---

## File format

| Property | Value |
|---|---|
| Container | AVI (RIFF) |
| Video | MJPEG, 320x240 (2.8") or 160x128 (1.8") |
| Frame size | 96 KB maximum (2.8"), 28 KB maximum (1.8") |
| Audio | PCM signed 16-bit little-endian, 22050 Hz mono |
| Frame rate | 12-30 fps |
| Card filesystem | FAT32 |

A three-minute clip at 15 fps and Balanced quality is typically 20-30 MB on the 2.8" build. At 160x128 the same clip is a fraction of that.

---

## Performance notes

- **microSD:** 4 MHz SPI (2.8") and 2.5 MHz (1.8") are the stable rates on the tested wiring. 10 and 20 MHz mounted but failed under sustained playback.
- **Uploads:** about 105-120 KB/s at 2 Mbaud and about 80 KB/s at 921600, measured with 4 MB files on the 1.8" board.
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
      app_config.h        pins, limits and version for each board
      theme.h             palette and geometry
      lv_conf.h           LVGL configuration
    lib/
      AviPlayer/          AVI demuxer, MJPEG decode, frame pacing, zoom
      AviThumb/           header probe, thumbnail cache
      AudioOut/           I2S PCM output and ring buffer
      Uplink/             USB upload receiver, link speed, SD presence probe
    src/
      main.cpp            2.8" build: library, settings and player UI
      main_mini.cpp       1.8" build: encoder and button UI
    platformio.ini
    partitions.csv
  web/
    index.html            converter page
    styles.css            layout and theme
    app.js                queue, trim, ffmpeg, ZIP, esptool, device link
    zip.js                store-only ZIP writer
    coi-serviceworker.min.js
    flash/                prebuilt images: 2.8" (root), mini/, mini-buttons/
    assets/               wiring diagrams shown on the page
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
| `No SD card` / `Insert SD card` | FAT32 card; 2.8": CS on GPIO 9, MISO on GPIO 16; 1.8": CS on GPIO 5, MISO on GPIO 19 |
| `not an AVI file` | File must be RIFF/AVI, not an MP4 renamed to .avi |
| `unsupported frame size` | Reconvert with the right Display setting (320x240 or 160x128) |
| No sound | MAX98357A `VIN` and `SD` both on 3.3 V; speaker on SPK+ / SPK- |
| Wrong colours | `RGB565_BIG_ENDIAN` / `RGB565_LITTLE_ENDIAN` in `AviPlayer.cpp` |
| Choppy playback | Lower quality or frame rate; keep the card at 4 MHz |
| Touch pauses by itself | Check the touch debounce in `readTouch()`; verify the shared SPI wiring |
| Upload stops partway | Flash firmware 1.3.0 and reload the converter page; it retries at 921600 if 2 Mbaud is unreliable |
| Port busy | Close PlatformIO, Arduino or any other serial monitor |
| Hosted converter stalls | Reload once so the COOP/COEP service worker can take control |
| Local converter will not start | Serve `web/` over HTTP; do not open `index.html` directly |
| Flash cannot sync | Hold BOOT while clicking Flash firmware |
| 1.8" picture upside down | Settings -> Pic -> Rotate 180 |
| 1.8" encoder turns the wrong way | Swap the CLK and DT wires |
| 1.8" buttons do nothing | Flash the buttons build (`mini_buttons`); each button goes from its GPIO to GND |

---

## Repository topics

```text
esp32, esp32-s3, video-player, mjpeg, avi, ili9341, st7735, xpt2046,
rotary-encoder, lvgl, platformio, ffmpeg-wasm, web-serial, esptool,
embedded, handheld, microsd, max98357a, cpp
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
