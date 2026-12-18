# zx-rgbi-to-vga-hdmi (RP2040 Zero)

A low-latency digital **RGBI-to-VGA and HDMI/DVI video converter** for **ZX Spectrum and compatible retro computers** (ZX Spectrum 48K/128K/+2/+3, Pentagon, Scorpion, Profi, ATM Turbo, etc.), running on the **RP2040 Zero** and built with the native **Raspberry Pi Pico SDK** (`v2.3.1`) and **CMake**.

## Version 0.2 — Changelog

- **Quick Frame Blend Toggle**: Added instant frame blend mode on/off switching via the onboard **BOOT button**, no need to open the OSD menu.
- Various bugfixes and stability improvements.

- **14 December 2026 Added new (by HRDY)**
- Improved Scandoubler — enhanced stability and video output quality.
- Add Web Interface — added new configuration options for easier parameter tuning.
- Other Improvements — minor bug fixes and code optimizations.

- **18 December 2026 Added new (by HRDY)**
- VGA Scandoubler — added pixel clock genlock and frame blend modes for smoother video output.
- HDMI Scandoubler — added line length genlock support for improved synchronization.
- Web Interface — added an HDMI/VGA output switch and **screen capture over USB serial**.
---

> **License & Derivative Work Notice:** This project is free software licensed under the **GNU General Public License v3.0 (GPL-3.0)** — see [LICENSE](LICENSE) and [NOTICE](NOTICE) for full derivative attribution and modification details.

---

## Key Features

### Video Capture & Pixel Clock Auto-Detection
- **Automatic Pixel Clock Detection (`CAP_F`)**: Dynamically measures the incoming pixel clock and switches capture mode cleanly without manual frequency entry:
  - **`14 MHz`**: Automatically selects **512×192 Monochrome** (when `ALLOW 512X192` is enabled) or **standard RGBI via 1:2 clock divider** (when `ALLOW 512X192` is disabled), with H-sync-locked edge parity so the sampling phase stays deterministic across resets.
  - **`7 MHz`**: Standard 1:1 4-bit RGBI capture.
  - **`3.5 MHz` (Dual-Edge DDR)**: Captures RGBI data on **both rising and falling edges** of the clock to reconstruct a full `7 MHz` pixel stream from half-rate pixel clocks.
- **512×192 Monochrome Mode**: Supports `14 MHz` hi-res 1-bit monochrome capture (centered cleanly on both VGA and HDMI/DVI outputs) with dedicated per-mode `H_POS`, `V_POS`, and `DELAY` settings.
- **Sync & Polarity Flexibility**: Supports both **Composite Sync** (`CSYNC` on `SSI/HS`, default) and **Separate Sync** (`HSYNC + VSYNC`), plus an individual per-pin **Inversion Mask** (`F`, `SSI`, `KSI`, `I`, `R`, `G`, `B`) defaulting to non-inverted inputs.
- **Full-Pixel `DELAY` Phase Tuning**: Adjusts PIO sampling phase inside the pixel window across all capture rates (`3.5 MHz DDR`, `7 MHz RGBI`, `14 MHz/2 RGBI`, `14 MHz MONO`) to eliminate single-color skew caused by cable or logic-gate propagation delays.

### Frame Blend (Anti-Flicker for Multicolor / Gigascreen)
- **Frame Blend Mode (`FRAME BLEND`)**: Temporal 2-frame averaging designed to eliminate flicker on rapidly alternating frames such as **Multicolor**, **Gigascreen**, and similar ZX Spectrum video effects.
  - **Quick toggle**: Press the onboard **BOOT button** to instantly switch frame blend on/off without opening the OSD menu.
  - **VGA limitation**: Limited to **64 colors** due to the 2-bit-per-channel resistor DAC (4 intensity levels per R/G/B channel).
  - **HDMI/DVI**: Renders the **full blended palette without the 64-color DAC limitation**, encoding all unique 2-frame RGBI combinations directly via TMDS.

### Video Output & Experimental VGA Scandoubler
- **Automatic Output Detection**: Detects whether a VGA resistor DAC or an HDMI/DVI sink is connected at boot (manual switch by holding `SEL` for 5+ seconds).
- **Supported Resolutions**:
  - **HDMI/DVI**: `640×480 @ 60Hz`, `720×576 @ 50Hz`.
  - **VGA**: `640×480 @ 60Hz`, `768×576 @ 60Hz`, `800×600 @ 60Hz`, `1024×768 @ 60Hz` (`DIV3` / `DIV4`), `1280×1024 @ 60Hz` (`DIV3` / `DIV4`).
- **Experimental VGA Scandoubler (`SCANDOUBLER`)**: Line-doubled `576p @ 50Hz` genlock mode (**works on VGA output only**) that tracks the incoming `50 Hz` frame period via smooth PIO clock-divider adjustments with sub-block line-0 timestamp interpolation (`FRAME BLEND` and `X1/X3` buffering are automatically disabled while `SCANDOUBLER` is active).
- **Scanlines**: Optional CRT-style scanline filter on VGA (`DIV3`, `DIV4`, and `SCANDOUBLER` modes).
- **Buffering Control**: Switchable `X3` (triple buffering, tear-free) or `X1` (single buffer, lowest latency).

### Configuration & Persistence
- **On-Screen Display (OSD) Menu**: 3-button local interface (`UP`, `DOWN`, `SEL`) overlaid directly on the video output with live status bar showing the active capture mode.
- **USB Serial Web Page**: Configuration and screen capture over USB CDC from a Web Serial page (see [web/README.md](web/README.md)).
- **CRC-32 Protected Flash Storage**: All video, sync, shift, delay, and inversion settings are validated by CRC-32 and stored in flash memory.

---

## Hardware Connections (RP2040 Zero)

| Function | GPIO Pins | Notes |
|---|---|---|
| Capture Data (`B, G, R, I`) | `GPIO0..GPIO3` | `GPIO0` = `B`, `GPIO1` = `G`, `GPIO2` = `R`, `GPIO3` = `I` |
| Sync Inputs (`HS / CSYNC`, `VS`) | `GPIO4`, `GPIO5` | `GPIO4` = `HSYNC` or `CSYNC`, `GPIO5` = `VSYNC` |
| Pixel Clock (`CAP_F`) | `GPIO6` | Auto-detects `3.5 MHz`, `7 MHz`, or `14 MHz` |
| VGA / DVI Output | `GPIO8..GPIO15` | `GPIO8..GPIO13` RGB/TMDS data, `GPIO14..GPIO15` HV sync / TMDS clock |
| OSD Control Buttons | `GPIO26..GPIO28` | `GPIO26` = `UP`, `GPIO27` = `DOWN`, `GPIO28` = `SEL` (active LOW, internal pull-up) |
| Status LED | Onboard WS2812 | Driven via `PIO0 SM2` |

Analog RGB-to-RGBI conversion schematics and board reference files are located in [`hardware/`](hardware/), based on [hoglet67/RGBtoHDMI](https://github.com/hoglet67/RGBtoHDMI).

---

## Building from Source

### Prerequisites
- **Raspberry Pi Pico SDK** `2.3.1`
- **ARM GNU Toolchain** (`arm-none-eabi-gcc`)
- **CMake** (`>= 3.13`) and **Ninja** (or Make)

### Build Commands
```bash
export PICO_SDK_PATH=/path/to/pico-sdk
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

This produces `build/ZX_RGBI_TO_VGA_HDMI.uf2`. Hold `BOOTSEL` on the RP2040 Zero while plugging in USB and copy the `.uf2` file onto the `RPI-RP2` mass-storage drive.

> **Note:** QSPI flash divider is configured with `PICO_FLASH_SPI_CLKDIV=4` in `CMakeLists.txt` so high system clocks (`270 MHz` in `720×576`) remain safely within flash timing limits, and all time-critical video DMA ISRs run entirely from SRAM.

---

## Documentation

- [OSD Menu Guide](docs/OSD_MENU_GUIDE.md) — button controls, OSD menu layout, and tuning options.
- [VGA Timings](docs/VGA_TIMINGS.md) — timing tables for all supported VGA and HDMI/DVI output modes.

---

## Upstream Projects & GPLv3 Attribution

This repository is a **derivative work** under the **GNU General Public License v3.0 (GPL-3.0)**, based on:

- **[osemenyuk-114/zx-rgbi-to-vga-hdmi](https://github.com/osemenyuk-114/zx-rgbi-to-vga-hdmi)** — Pico SDK / CMake firmware port, OSD menu, VGA/DVI drivers, serial menu, and CRC-32 settings storage.
- **[AlexEkb4ever/ZX_RGBI2VGA-HDMI](https://github.com/AlexEkb4ever/ZX_RGBI2VGA-HDMI/)** — Original RP2040 RGBI-to-VGA/HDMI converter firmware and hardware designs.
- **[tchv71/RGBI_TO_VGA](https://github.com/tchv71/RGBI_TO_VGA)** — Foundational RP2040 PIO RGBI capture and VGA output codebase.
- **[hoglet67/RGBtoHDMI](https://github.com/hoglet67/RGBtoHDMI)** — Analog RGB to digital RGBI converter stage design.

In accordance with **GPLv3 Section 5**, this fork prominently marks its modifications (RP2040 Zero focus with keyboard/USB/Gotek modules removed, `FRAME BLEND`, `512×192` Monochrome, `14/7/3.5 MHz` pixel-clock auto-detection with DDR capture, experimental VGA `SCANDOUBLER`, `768×576@60Hz` VGA mode, and full-pixel `DELAY` phase tuning) in [NOTICE](NOTICE) and source headers, and distributes the entire work under the same **GPL-3.0** license ([LICENSE](LICENSE)).

This program is distributed in the hope that it will be useful, **WITHOUT ANY WARRANTY**; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
