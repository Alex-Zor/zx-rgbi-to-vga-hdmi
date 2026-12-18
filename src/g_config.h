/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "pico.h"
#include "pico/time.h"

#define FW_VER "0.2"
#define FW_VERSION FW_VER
#define HW_VERSION "RP2040 Zero"
#define GIT_REPO_URL_1 "github.com/Alex-Zor/"
#define GIT_REPO_URL_2 "zx-rgbi-to-vga-hdmi"

#define VIDEO_OUTPUT_AUTO_DETECT
#define WS2812_LED_ENABLE

#define DVI_PIN_D0 8
#define DVI_PIN_CLK0 (DVI_PIN_D0 + 6)
#define VGA_PIN_D0 DVI_PIN_D0
#define CAP_PIN_D0 0
#define OSD_BTN_UP 26
#define OSD_BTN_DOWN 27
#define OSD_BTN_SEL 28

// capture pins bit positions
#define CAP_B 0
#define CAP_G 1
#define CAP_R 2
#define CAP_I 3
#define CAP_HS 4
#define CAP_VS 5
#define CAP_F 6

// capture GPIO pin numbers
#define CAP_HS_PIN (CAP_PIN_D0 + CAP_HS)
#define CAP_VS_PIN (CAP_PIN_D0 + CAP_VS)
#define CAP_F_PIN (CAP_PIN_D0 + CAP_F)

// PIO and SM for DVI
#define PIO_DVI pio0
#define DREQ_PIO_DVI DREQ_PIO0_TX0
#define SM_DVI 0
#define SM_DVI_CONV (SM_DVI + 1)

// PIO and SM for VGA
#define PIO_VGA pio0
#define DREQ_PIO_VGA DREQ_PIO0_TX0
#define SM_VGA 0

// capture PIO and SM
#define PIO_CAP pio1
#define DREQ_PIO_CAP DREQ_PIO1_RX0
#define SM_CAP 0

// PIO and SM for WS2812B RGB LED (on PIO0 to avoid PIO1 memory pressure)
#define PIO_WS2812 pio0
#define SM_WS2812 2

typedef enum video_out_type_t
{
  OUTPUT_TYPE_MIN,
  DVI = OUTPUT_TYPE_MIN,
  VGA,
  OUTPUT_TYPE_MAX = VGA,
} video_out_type_t;

typedef enum video_out_mode_t
{
  VIDEO_MODE_MIN,
  MODE_640x480_60Hz = VIDEO_MODE_MIN,
  MODE_720x576_50Hz,
  MODE_800x600_60Hz,
  MODE_1024x768_60Hz_d3,
  MODE_1024x768_60Hz_d4,
  MODE_1280x1024_60Hz_d3,
  MODE_1280x1024_60Hz_d4,
  MODE_768x576_60Hz,
  VIDEO_MODE_MAX = MODE_768x576_60Hz,
} video_out_mode_t;

#define VIDEO_MODE_DVI_MAX MODE_720x576_50Hz

// scandoubler genlock: by the pixel clock (the line length on DVI), where the correction lines (frame length
// changes) are placed, or none
typedef enum genlock_pos_t
{
  GENLOCK_POS_MIN,
  GENLOCK_CLOCK = GENLOCK_POS_MIN, // no frame length steps: the phase is held by the pixel clock (DVI: line length)
  GENLOCK_V_FRONT_PORCH,
  GENLOCK_V_SYNC,
  GENLOCK_LAST_ACTIVE_LINE,
  GENLOCK_OFF, // constant output timing: a frame is repeated or skipped when the input drifts by a frame
  GENLOCK_POS_MAX = GENLOCK_OFF,
} genlock_pos_t;

// frame blend (RGBI): how the current and the previous frame are shown together
typedef enum frame_blend_t
{
  FRAME_BLEND_MIN,
  FRAME_BLEND_OFF = FRAME_BLEND_MIN,
  FRAME_BLEND_MIX,       // color average of the two frames
  FRAME_BLEND_MIX_3_1,   // VGA: 3/4 of the new frame and 1/4 of the previous one (MIX on DVI)
  FRAME_BLEND_LINES,     // VGA scandoubler: the doubled line shows the previous frame (MIX elsewhere)
  FRAME_BLEND_LINES_3_1, // VGA scandoubler: the doubled line shows MIX, 3/4 new in sum (MIX 3:1 elsewhere)
  FRAME_BLEND_DOTS,      // VGA scandoubler: checkerboard of the two frames (MIX elsewhere)
  FRAME_BLEND_DOTS_3_1,  // VGA scandoubler: checkerboard of the new frame and MIX, 3/4 new (MIX 3:1 elsewhere)
  FRAME_BLEND_PATTERN,   // VGA scandoubler: black and white pixel checkerboard to set the monitor phase (MIX elsewhere)
  FRAME_BLEND_MAX = FRAME_BLEND_PATTERN,
} frame_blend_t;

// VGA resistor DAC of each color channel into the 75 Ohm monitor input: the MIX 3:1 frame blend picks
// the nearest DAC level to the mixed color (the original board design uses 390 / 820 Ohm)
#define VGA_DAC_R_HIGH_BIT 300 // Ohm, pin of the high bit (normal colors)
#define VGA_DAC_R_LOW_BIT 1000 // Ohm, pin of the low bit

typedef enum capture_mode_t
{
  CAP_MODE_RGBI = 0,      // 7 MHz, 416x304, 4-bit RGBI
  CAP_MODE_RGBI_3_5M,     // 3.5 MHz dual-edge DDR -> 7 MHz, 416x304, 4-bit RGBI
  CAP_MODE_RGBI_14M_DIV2, // 14 MHz / 2 divider -> 7 MHz, 416x304, 4-bit RGBI
  CAP_MODE_MONO,          // 14 MHz, 736x304, 1-bit monochrome (512x192)
} capture_mode_t;

typedef struct settings_t
{
  video_out_type_t video_out_type;
  video_out_mode_t video_out_mode;
  bool scanlines_mode;
  bool buffering_mode;
  uint8_t frame_blend; // frame_blend_t
  bool scandoubler_mode;
  bool video_sync_mode;
  bool allow_512x192;
  uint8_t pin_inversion_mask;
  int8_t delay;
  int16_t shX;
  int16_t shY;
  int8_t delay_mono;
  int16_t shX_mono;
  int16_t shY_mono;
  uint8_t scandoubler_h_front_porch; // scandoubler sync timing (line and frame length are fixed)
  uint8_t scandoubler_h_sync_pulse;
  uint8_t scandoubler_v_front_porch;
  uint8_t scandoubler_v_sync_pulse;
  uint8_t scandoubler_sync_polarity;
  genlock_pos_t scandoubler_genlock_pos;
  uint32_t crc;
} settings_t;

#define VIDEO_SYNC_MODE_DEF false // false = composite (CSYNC on HS), true = separate (HS + VS)
#define SCANDOUBLER_MODE_DEF false
#define ALLOW_512X192_DEF false
#define PIN_INVERSION_MASK 0x7f
#define PIN_INVERSION_MASK_DEF 0x00

typedef struct video_mode_t
{
  uint32_t sys_freq;
  float pixel_freq;
  uint16_t h_visible_area;
  uint16_t v_visible_area;
  uint16_t whole_line;
  uint16_t whole_frame;
  uint8_t h_front_porch;
  uint8_t h_sync_pulse;
  uint8_t h_back_porch;
  uint8_t v_front_porch;
  uint8_t v_sync_pulse;
  uint8_t v_back_porch;
  uint8_t sync_polarity;
  uint8_t div;
  int16_t shX;
  int16_t shY;
} video_mode_t;

extern video_mode_t *video_modes[VIDEO_MODE_MAX + 1];

extern uint8_t g_v_buf[];
extern volatile capture_mode_t active_capture_mode;
extern volatile capture_mode_t detected_capture_mode;

// settings MIN values
#define VIDEO_OUT_TYPE_MIN OUTPUT_TYPE_MIN
#define VIDEO_OUT_MODE_MIN VIDEO_MODE_MIN
#define DELAY_MIN 0
#define shX_MIN 0
#define shY_MIN 0
#define shX_MONO_MIN 0
#define shY_MONO_MIN 0
#define SCANDOUBLER_H_FRONT_PORCH_MIN 2
#define SCANDOUBLER_H_SYNC_PULSE_MIN 8
#define SCANDOUBLER_V_FRONT_PORCH_MIN 1
#define SCANDOUBLER_V_SYNC_PULSE_MIN 1
#define SCANDOUBLER_GENLOCK_POS_MIN GENLOCK_POS_MIN

// settings MAX values
#define VIDEO_OUT_TYPE_MAX OUTPUT_TYPE_MAX
#define VIDEO_OUT_MODE_MAX VIDEO_MODE_MAX
#define DELAY_MAX 31
#define shX_MAX 100
#define shY_MAX 100
#define shX_MONO_MAX 250
#define shY_MONO_MAX 150
#define SCANDOUBLER_H_FRONT_PORCH_MAX 128
#define SCANDOUBLER_H_SYNC_PULSE_MAX 128
#define SCANDOUBLER_H_PORCH_SYNC_MAX 142 // front porch + sync: keeps back porch >= 2 (864 - 720 - 2)
#define SCANDOUBLER_V_FRONT_PORCH_MAX 19
#define SCANDOUBLER_V_SYNC_PULSE_MAX 10
#define SCANDOUBLER_V_PORCH_SYNC_MAX 20 // front porch + sync: keeps back porch >= 6 at the shortest genlock frame (602 - 576 - 20)
#define SCANDOUBLER_SYNC_POLARITY_MASK 0xc0
#define SCANDOUBLER_GENLOCK_POS_MAX GENLOCK_POS_MAX

// settings DEFAULT values
#define VIDEO_OUT_TYPE_DEF VGA
#define VIDEO_OUT_MODE_DEF MODE_640x480_60Hz
#define DELAY_DEF 15
#define shX_DEF 68
#define shY_DEF 34
#define DELAY_MONO_DEF 15
#define shX_MONO_DEF 136
#define shY_MONO_DEF 34
#define SCANDOUBLER_H_FRONT_PORCH_DEF 12 // same as 720x576 @50Hz
#define SCANDOUBLER_H_SYNC_PULSE_DEF 64
#define SCANDOUBLER_V_FRONT_PORCH_DEF 5
#define SCANDOUBLER_V_SYNC_PULSE_DEF 5
#define SCANDOUBLER_SYNC_POLARITY_DEF 0b11000000 // negative
#define SCANDOUBLER_GENLOCK_POS_DEF GENLOCK_CLOCK

// video timing
// 64 us - duration of a single scanline, 12 us - combined duration of the front porch, horizontal sync pulse, and back porch
#define ACTIVE_VIDEO_TIME (64 - 12)

// RGBI (7 MHz) video buffer: 4-bit per pixel (2 pixels per byte), triple buffer (416x304)
// When frame_blend is enabled in RGBI mode, g_v_buf is partitioned into 4 buffers of 328x288
// (4 * 164 * 288 = 188,928 B <= V_BUF_SZ * 3 = 189,696 B) for tear-free 2-frame averaging.
#define RGBI_FREQ_MHZ 8
#define V_BUF_W (ACTIVE_VIDEO_TIME * RGBI_FREQ_MHZ)
#define V_BUF_H 304
#define V_BUF_STRIDE (V_BUF_W / 2)
#define V_BUF_SZ (V_BUF_H * V_BUF_STRIDE)

#define V_BUF_BLEND_W 328
#define V_BUF_BLEND_H 288
#define V_BUF_BLEND_STRIDE (V_BUF_BLEND_W / 2)
#define V_BUF_BLEND_SZ (V_BUF_BLEND_H * V_BUF_BLEND_STRIDE)

// Monochrome (14 MHz) video buffer: 1-bit per pixel (8 pixels per byte), triple buffer
// 52 us * 14 MHz = 728 active pixels (rounded to 736 for 32-bit stride alignment)
#define MONO_FREQ_MHZ 14
#define MONO_ACTIVE_W (ACTIVE_VIDEO_TIME * MONO_FREQ_MHZ)
#define MONO_BUF_W 736
#define MONO_BUF_H 304
#define MONO_BUF_STRIDE (MONO_BUF_W / 8)
#define MONO_BUF_SZ (MONO_BUF_H * MONO_BUF_STRIDE)

// select scanline thickness for the 1024x768 and 1280x1024 DIV4 video modes
#define SCANLINES_USE_THIN
