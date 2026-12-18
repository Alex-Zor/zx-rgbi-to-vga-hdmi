/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "hardware/gpio.h"
#include "hardware/sync.h"

#include "g_config.h"
#include "video_output.h"
#include "dvi.h"
#include "v_buf.h"
#include "vga.h"

#ifdef OSD_ENABLE
#include "osd.h"
#endif

extern settings_t settings;
video_out_type_t active_video_output = VIDEO_OUT_TYPE_DEF;
volatile bool video_output_blank = false;
// black picture with the sync kept, for a faster screen capture; back on at video_output_hidden_until
volatile bool video_output_hidden = false;
uint64_t video_output_hidden_until = 0;

video_mode_t video_mode;
int16_t h_visible_area;
int16_t h_margin;
int16_t v_visible_area;
int16_t v_margin;

video_out_type_t detect_video_output_type()
{
  // VGA DAC per color channel:
  //
  //   D0 --- 820 Ohm ----+
  //                      |
  //   D1 --- 390 Ohm ----+--- 75 Ohm --- GND (monitor termination)
  //
  // Drive D0 (820 Ohm) LOW, read D1 (390 Ohm) with internal pull-up (~50KOhm).
  //   VGA (no monitor):   D0-D1 path = 390 + 820 = 1210 Ohm    -> reads LOW
  //   VGA (with monitor): D1-GND = 390 + (820||75) = ~459 Ohm  -> reads LOW
  //   HDMI/DVI:           >1MOhm isolation, pull-up wins       -> reads HIGH

  const uint pins_out[] = {
      VGA_PIN_D0,
      VGA_PIN_D0 + 2,
      VGA_PIN_D0 + 4,
  };
  const uint pins_in[] = {
      VGA_PIN_D0 + 1,
      VGA_PIN_D0 + 3,
      VGA_PIN_D0 + 5,
  };

  const int num_pairs = 3;

  for (int i = 0; i < num_pairs; i++)
  {
    gpio_init(pins_out[i]);
    gpio_set_dir(pins_out[i], GPIO_OUT);
    gpio_put(pins_out[i], 0);

    gpio_init(pins_in[i]);
    gpio_set_dir(pins_in[i], GPIO_IN);
    gpio_pull_up(pins_in[i]);
  }

  sleep_ms(2);

  int high_count = 0;
  for (int i = 0; i < num_pairs; i++)
  {
    if (gpio_get(pins_in[i]))
      high_count++;
  }

  // clean up: disable pulls, set pins back to inputs
  for (int i = 0; i < num_pairs; i++)
  {
    gpio_disable_pulls(pins_in[i]);
    gpio_disable_pulls(pins_out[i]);
    gpio_set_dir(pins_out[i], GPIO_IN);
    gpio_deinit(pins_out[i]);
    gpio_deinit(pins_in[i]);
  }

  // majority vote: if at least 2 of 3 pairs read HIGH -> HDMI/DVI
  return (high_count >= 2) ? DVI : VGA;
}

void set_video_mode_params(video_mode_t v_mode)
{
  video_mode = v_mode;

  // VGA scandoubler sync timing (working copy only, line and frame length unchanged)
  if (scandoubler_active)
  {
    video_mode.h_front_porch = settings.scandoubler_h_front_porch;
    video_mode.h_sync_pulse = settings.scandoubler_h_sync_pulse;
    video_mode.v_front_porch = settings.scandoubler_v_front_porch;
    video_mode.v_sync_pulse = settings.scandoubler_v_sync_pulse;
    video_mode.sync_polarity = settings.scandoubler_sync_polarity;
  }

  if (active_capture_mode == CAP_MODE_MONO)
  {
    uint8_t h_div = (video_mode.h_visible_area >= 1024) ? 2 : 1;
    // Align logical pairs to multiple of 4 (8 pixels = 1 byte of MONO buffer)
    h_visible_area = (uint16_t)(((video_mode.h_visible_area + 7) & ~7) / (h_div * 8)) * 4;
    h_margin = (h_visible_area - (MONO_ACTIVE_W / 2)) / 2;

    if (h_margin < 0)
      h_margin = 0;

    h_visible_area -= h_margin * 2;

    v_visible_area = MONO_BUF_H * video_mode.div;
    v_margin = ((int16_t)((video_mode.v_visible_area - v_visible_area) / (video_mode.div * 2) + 0.5)) * video_mode.div;
    if (v_margin < 0)
      v_margin = 0;
    return;
  }

  h_visible_area = (uint16_t)(video_mode.h_visible_area / (video_mode.div * 4)) * 2;
  uint16_t rgbi_pairs = rgbi_buf_w / 2;
  uint16_t target_pairs = (uint16_t)(7 * (ACTIVE_VIDEO_TIME / 2));
  if (rgbi_pairs < target_pairs)
    target_pairs = rgbi_pairs;
  h_margin = (h_visible_area - target_pairs) / 2;

  if (h_margin < 0)
    h_margin = 0;

  h_visible_area -= h_margin * 2;

  v_visible_area = rgbi_buf_h * video_mode.div;
  v_margin = ((int16_t)((video_mode.v_visible_area - v_visible_area) / (video_mode.div * 2) + 0.5)) * video_mode.div;

  if (v_margin < 0)
    v_margin = 0;
}

video_out_mode_t get_effective_video_out_mode()
{
  return (active_video_output == VGA && settings.scandoubler_mode) ? MODE_720x576_50Hz : settings.video_out_mode;
}

void start_video_output(video_out_type_t output_type)
{
  active_video_output = output_type;
  set_scandoubler_mode(settings.scandoubler_mode && (output_type == VGA));
  set_frame_blend_mode(settings.frame_blend);

  set_video_mode_params(*(video_modes[get_effective_video_out_mode()]));

#ifdef OSD_ENABLE
  osd_set_position();
#endif

  switch (output_type)
  {
  case DVI:
    start_dvi();
    break;

  case VGA:
    start_vga();
    break;

  default:
    break;
  }
}

void stop_video_output()
{
  switch (active_video_output)
  {
  case DVI:
    stop_dvi();
    break;

  case VGA:
    stop_vga();
    break;

  default:
    break;
  }
}

void set_scanlines_mode()
{
  if (settings.video_out_type == VGA)
    set_vga_scanlines_mode(settings.scanlines_mode);
}

void apply_frame_blend_mode(bool enabled)
{
  extern volatile bool restart_capture;

  video_output_blank = true;
  __dmb();
  sleep_us(100); // Ensure any in-flight output ISR completes before reconfiguring buffers

  set_frame_blend_mode(enabled);
  set_video_mode_params(*(video_modes[get_effective_video_out_mode()]));

#ifdef OSD_ENABLE
  osd_set_position();
#endif

  __dmb();
  restart_capture = true;
  __dmb();
  while (restart_capture)
    tight_loop_contents();

  video_output_blank = false;
  __dmb();
}

// next frame blend mode for the menus: MIX 3:1 only on VGA, LINES and DOTS only with the VGA scandoubler
uint8_t next_frame_blend_mode(uint8_t mode)
{
  uint8_t max = scandoubler_active ? FRAME_BLEND_MAX : ((active_video_output == VGA) ? FRAME_BLEND_MIX_3_1 : FRAME_BLEND_MIX);
  return (mode >= max) ? FRAME_BLEND_OFF : mode + 1;
}

void apply_scandoubler_mode(bool enabled)
{
  extern volatile bool restart_capture;

  stop_video_output();
  settings.scandoubler_mode = enabled;
  set_scandoubler_mode(enabled && (active_video_output == VGA));
  set_frame_blend_mode(settings.frame_blend);
  __dmb();

  restart_capture = true;
  __dmb();
  while (restart_capture)
    tight_loop_contents();

  set_scanlines_mode();
  start_video_output(active_video_output);
}

void draw_welcome_screen(video_mode_t video_mode)
{
  uint8_t *v_buf = (uint8_t *)get_v_buf_out();

  if (active_capture_mode == CAP_MODE_MONO)
  {
    for (int y = 0; y < MONO_BUF_H; y++)
      for (int x_byte = 0; x_byte < MONO_BUF_STRIDE; x_byte++)
        *v_buf++ = ((x_byte >> 2) & 1) ? 0xFF : 0x00;
    return;
  }

  int16_t h_vis = (uint16_t)(video_mode.h_visible_area / (video_mode.div * 4)) * 4;
  int16_t target_w = 7 * ACTIVE_VIDEO_TIME;
  if (rgbi_buf_w < target_w)
    target_w = rgbi_buf_w;
  int16_t h_marg = h_vis - target_w;

  if (h_marg < 0)
    h_marg = 0;

  h_vis -= h_marg;

  for (int y = 0; y < rgbi_buf_h; y++)
    for (int x = 0; x < rgbi_buf_w; x++)
    {
      uint8_t i = 0x0f & ~(uint8_t)((16 * x) / h_vis);
      uint8_t R = (i & 4) ? ((i & 1) ? 0b0100 : 0b1100) : 0;
      uint8_t G = (i & 8) ? ((i & 1) ? 0b0010 : 0b1010) : 0;
      uint8_t B = (i & 2) ? ((i & 1) ? 0b0001 : 0b1001) : 0;
      uint8_t c = R | G | B;

      if (x & 1)
        *v_buf++ |= c << 4;
      else
        *v_buf = c & 0x0f;
    }
}

void draw_welcome_screen_h(video_mode_t video_mode)
{
  uint8_t *v_buf = (uint8_t *)get_v_buf_out();

  if (active_capture_mode == CAP_MODE_MONO)
  {
    for (int y = 0; y < MONO_BUF_H; y++)
    {
      uint8_t val = ((y >> 4) & 1) ? 0xFF : 0x00;
      memset(&v_buf[y * MONO_BUF_STRIDE], val, MONO_BUF_STRIDE);
    }
    return;
  }

  int16_t v_marg = ((int16_t)((video_mode.v_visible_area - rgbi_buf_h * video_mode.div) / (video_mode.div * 2) + 0.5)) * video_mode.div * 2;

  if (v_marg < 0)
    v_marg = 0;

  uint16_t v_vis = video_mode.v_visible_area - v_marg;

  for (int y = 0; y < rgbi_buf_h; y++)
  {
    uint8_t i = (16 * y * video_mode.div) / v_vis;
    uint8_t R = (i & 4) ? ((i & 1) ? 0b0100 : 0b1100) : 0;
    uint8_t G = (i & 8) ? ((i & 1) ? 0b0010 : 0b1010) : 0;
    uint8_t B = (i & 2) ? ((i & 1) ? 0b0001 : 0b1001) : 0;
    uint8_t c = R | G | B;

    for (int x = 0; x < rgbi_buf_stride; x++)
    {
      c |= c << 4;
      *v_buf++ = c;
    }
  }
}

const char nosignal[14][115] = {
    "xx      xx      xxxxxx                  xxxxxx      xxxxxx      xxxxxx      xx      xx        xx        xx",
    "xx      xx     xxxxxxxx                xxxxxxxx     xxxxxx     xxxxxxxx     xx      xx       xxxx       xx",
    "xxx     xx    xxx    xxx              xxx    xxx      xx      xxx    xxx    xxx     xx      xxxxxx      xx",
    "xxx     xx    xx      xx              xx      xx      xx      xx      xx    xxx     xx     xxx  xxx     xx",
    "xxxx    xx    xx      xx              xx              xx      xx            xxxx    xx    xxx    xxx    xx",
    "xxxxx   xx    xx      xx              xxx             xx      xx            xxxxx   xx    xx      xx    xx",
    "xx xxx  xx    xx      xx               xxxxxxx        xx      xx            xx xxx  xx    xx      xx    xx",
    "xx  xxx xx    xx      xx                xxxxxxx       xx      xx    xxxx    xx  xxx xx    xx      xx    xx",
    "xx   xxxxx    xx      xx                     xxx      xx      xx    xxxx    xx   xxxxx    xxxxxxxxxx    xx",
    "xx    xxxx    xx      xx                      xx      xx      xx      xx    xx    xxxx    xxxxxxxxxx    xx",
    "xx     xxx    xx      xx              xx      xx      xx      xx      xx    xx     xxx    xx      xx    xx",
    "xx     xxx    xxx    xxx              xxx    xxx      xx      xxx    xxx    xx     xxx    xx      xx    xx",
    "xx      xx     xxxxxxxx                xxxxxxxx     xxxxxx     xxxxxxxx     xx      xx    xx      xx    xxxxxxxxxx",
    "xx      xx      xxxxxx                  xxxxxx      xxxxxx      xxxxxx      xx      xx    xx      xx    xxxxxxxxxx",
};

void draw_no_signal(video_mode_t video_mode)
{
  uint8_t *v_buf = (uint8_t *)get_v_buf_out();

  if (active_capture_mode == CAP_MODE_MONO)
  {
    uint8_t h_div = (video_mode.h_visible_area >= 1024) ? 2 : 1;
    uint16_t h_vis = (uint16_t)(((video_mode.h_visible_area + 7) & ~7) / h_div);
    if (h_vis > MONO_ACTIVE_W)
      h_vis = MONO_ACTIVE_W;
    int16_t v_marg = ((int16_t)((video_mode.v_visible_area - MONO_BUF_H * video_mode.div) / (video_mode.div * 2) + 0.5)) * video_mode.div * 2;
    if (v_marg < 0)
      v_marg = 0;

    uint16_t y = (video_mode.v_visible_area - v_marg) / (video_mode.div * 2) - 7;
    uint16_t x_px = (h_vis - 114) / 2;

    memset(v_buf, 0, MONO_BUF_SZ);

    for (int row = 0; row < 14; ++row)
      for (int col = 0; col < 114; ++col)
      {
        if (nosignal[row][col] == 'x')
        {
          uint16_t px = x_px + col;
          v_buf[(y + row) * MONO_BUF_STRIDE + (px >> 3)] |= (uint8_t)(1u << (7 - (px & 7)));
        }
      }
    return;
  }

  uint8_t c;
  uint8_t c2 = 0;

  int16_t h_vis = (uint16_t)(video_mode.h_visible_area / (video_mode.div * 4)) * 4;
  int16_t target_w = 7 * ACTIVE_VIDEO_TIME;
  if (rgbi_buf_w < target_w)
    target_w = rgbi_buf_w;
  int16_t h_marg = h_vis - target_w;

  if (h_marg < 0)
    h_marg = 0;

  int16_t v_marg = ((int16_t)((video_mode.v_visible_area - rgbi_buf_h * video_mode.div) / (video_mode.div * 2) + 0.5)) * video_mode.div * 2;

  if (v_marg < 0)
    v_marg = 0;

  uint16_t y = (video_mode.v_visible_area - v_marg) / (video_mode.div * 2);
  uint16_t x = (h_vis - h_marg - 114) / 4;

  memset(v_buf, 0, rgbi_buf_sz);

  for (int row = 0; row < 14; ++row)
    for (int col = 0; col < 114; ++col)
    {
      c = (nosignal[row][col] == 'x') ? 0b0111 : 0b0000;

      if (col & 1)
        v_buf[(y + row) * rgbi_buf_stride + x + col / 2] = c2 | (c << 4);
      else
        c2 = c;
    }
}