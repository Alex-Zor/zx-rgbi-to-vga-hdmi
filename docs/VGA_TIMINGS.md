# Video Timings

## Standard VGA Timing Parameters

| Mode | 640 × 480 | 768 × 576 | 800 × 600 | 1024 × 768 | 1280 × 1024 |
|---|---:|---:|---:|---:|---:|
| **Screen refresh rate** | 60 Hz | 60 Hz | 60 Hz | 60 Hz | 60 Hz |
| **Horizontal frequency** | 31.469 kHz | 36.000 kHz | 37.879 kHz | 48.363 kHz | 63.981 kHz |
| **Pixel frequency** | 25.2 MHz | 36.0 MHz | 40.0 MHz | 65.0 MHz | 108.0 MHz |
| **System clock (`clk_sys`)** | 252 MHz | 252 MHz | 240 MHz | 260 MHz | 252 / 243 MHz |
| | | | | | |
| **Horizontal timing (line)** | | | | | |
| **Horizontal sync polarity** | negative | negative | positive | negative | positive |
| **Visible area** | 640 | 768 | 800 | 1024 | 1280 |
| **Front porch** | 16 | 24 | 40 | 24 | 48 |
| **Sync pulse** | 96 | 80 | 128 | 136 | 112 |
| **Back porch** | 48 | 128 | 88 | 160 | 248 (240 d4) |
| **Whole line** | 800 | 1000 | 1056 | 1344 | 1688 (1680 d4) |
| | | | | | |
| **Vertical timing (frame)** | | | | | |
| **Vertical sync polarity** | negative | positive | positive | negative | positive |
| **Visible area** | 480 | 576 | 600 | 768 | 1024 |
| **Front porch** | 10 | 3 | 1 | 3 | 1 |
| **Sync pulse** | 2 | 4 | 4 | 6 | 3 |
| **Back porch** | 33 | 17 | 23 | 29 | 38 |
| **Whole frame** | 525 | 600 | 628 | 806 | 1066 |

## Extended Timing Parameters for DVI / HDMI (and VGA Scandoubler)

| Mode | 640 × 480 | 720 × 576 |
|---|---:|---:|
| **Screen refresh rate** | 60 Hz | 50 Hz (genlock in VGA Scandoubler) |
| **Horizontal frequency** | 31.469 kHz | 31.25 kHz |
| **Pixel frequency** | 25.2 MHz | 27.0 MHz |
| **System clock (`clk_sys`)** | 252 MHz | 270 MHz |
| | | |
| **Horizontal timing (line)** | | |
| **Horizontal sync polarity** | negative | negative |
| **Visible area** | 640 | 720 |
| **Front porch** | 16 | 12 |
| **Sync pulse** | 96 | 64 |
| **Back porch** | 48 | 68 |
| **Whole line** | 800 | 864 |
| | | |
| **Vertical timing (frame)** | | |
| **Vertical sync polarity** | negative | negative |
| **Visible area** | 480 | 576 |
| **Front porch** | 10 | 5 |
| **Sync pulse** | 2 | 5 |
| **Back porch** | 33 | 39 |
| **Whole frame** | 525 | 625 |
