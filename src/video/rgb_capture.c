/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "hardware/clocks.h"
#include "hardware/divider.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/timer.h"

#include "g_config.h"
#include "rgb_capture.h"
#include "video.pio.h"
#include "v_buf.h"
#include "video_output.h"

// Ring buffer configuration
#define CAP_LINE_LENGTH 2048
#define CAP_DMA_BUF_COUNT 8      // 8 x 2KB line buffers (16 KB total)
#define CAP_DMA_BUF_COUNT_LOG2 3 // log2(8) for ring wrapping

// Auto-detection parameters (4 DMA blocks = 8192 pixel samples)
// 3.5 MHz: 8192 / 3.5e6 = ~2340 us
// 7 MHz:   8192 / 7e6   = ~1170 us
// 14 MHz:  8192 / 14e6  = ~585 us
#define FREQ_DETECT_BLOCKS 4
#define FREQ_DETECT_THRESHOLD_14M_US 800
#define FREQ_DETECT_THRESHOLD_3_5M_US 1700
#define FREQ_DETECT_CONFIRM_COUNT 4

extern settings_t settings;
extern int16_t h_visible_area;
extern int16_t h_margin;
extern int16_t v_visible_area;
extern int16_t v_margin;
extern video_mode_t video_mode;

static int dma_ch0;
static int dma_ch1;
static uint offset;
static const pio_program_t *program = &pio_capture_1_div1_program;

static uint16_t h_sync_pulse_2;
static uint16_t v_sync_pulse;
static int16_t cap_blend_shX_comp = 0;
static int16_t cap_blend_shY_comp = 0;
static volatile uint8_t capture_sync_mask = (uint8_t)(1u << CAP_HS);

volatile uint32_t frame_count = 0;
volatile uint32_t measured_capture_freq_hz = 0;
volatile uint32_t cap_line0_start_us = 0;
volatile uint32_t cap_frame_period_us = 0;
volatile bool capture_paused = false;

static inline void __attribute__((always_inline)) capture_mark_line0(uint32_t rem_samples, uint8_t freq_mhz)
{
  uint32_t offset_us = rem_samples / freq_mhz;
  uint32_t now_us = time_us_32() - offset_us;
  uint32_t period_us = now_us - cap_line0_start_us;
  if (period_us >= 15000u && period_us <= 25000u)
    cap_frame_period_us = period_us;
  cap_line0_start_us = now_us;
}

// Ring buffer: 16 line buffers (32-bit aligned for fast word access)
static uint8_t cap_dma_buf[CAP_DMA_BUF_COUNT][CAP_LINE_LENGTH] __attribute__((aligned(4)));
static uint8_t *cap_dma_buf_addr[CAP_DMA_BUF_COUNT] __attribute__((aligned(CAP_DMA_BUF_COUNT * 4)));

// DMA handler persistent state (file-scope for start_capture reset)
static int cap_x_s;
volatile int cap_y_s; // capture line (below 0 after the V sync), read by the scandoubler output without genlock
static uint cap_CS_idx_s;
static uint8_t cap_pix8_s;
static uint16_t cap_acc_s;
static uint8_t cap_acc_bits_s;
static uint8_t cap_hs_high_s;
static uint8_t *cap_buf8_s;
static uint8_t *cap_buf;
static uint32_t cap_active_buf_idx;

// Frequency auto-detection state
static uint32_t freq_block_cnt;
static uint32_t freq_window_start_us;
static uint8_t mode_confirm_cnt;
static capture_mode_t candidate_mode;

int16_t set_capture_shX(int16_t shX)
{
  if (active_capture_mode == CAP_MODE_MONO)
  {
    if (shX > shX_MONO_MAX)
      settings.shX_mono = shX_MONO_MAX;
    else if (shX < shX_MONO_MIN)
      settings.shX_mono = shX_MONO_MIN;
    else
      settings.shX_mono = shX;

    return settings.shX_mono;
  }

  if (shX > shX_MAX)
    settings.shX = shX_MAX;
  else if (shX < shX_MIN)
    settings.shX = shX_MIN;
  else
    settings.shX = shX;

  return settings.shX;
}

int16_t set_capture_shY(int16_t shY)
{
  if (active_capture_mode == CAP_MODE_MONO)
  {
    if (shY > shY_MONO_MAX)
      settings.shY_mono = shY_MONO_MAX;
    else if (shY < shY_MONO_MIN)
      settings.shY_mono = shY_MONO_MIN;
    else
      settings.shY_mono = shY;

    return settings.shY_mono;
  }

  if (shY > shY_MAX)
    settings.shY = shY_MAX;
  else if (shY < shY_MIN)
    settings.shY = shY_MIN;
  else
    settings.shY = shY;

  return settings.shY;
}

int8_t set_capture_delay(int8_t delay)
{
  if (delay > DELAY_MAX)
    delay = DELAY_MAX;
  else if (delay < DELAY_MIN)
    delay = DELAY_MIN;

  if (active_capture_mode == CAP_MODE_MONO)
    settings.delay_mono = delay;
  else
    settings.delay = delay;

  if (program == &pio_capture_1_ddr_program)
  {
    // 3.5 MHz half-period is 143 ns (~34..38 clk_sys cycles): sweep d = 0..27 (~4..117 ns)
    uint8_t d = (uint8_t)(((uint32_t)delay * 7u) >> 3);
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_delay1] = pio_encode_nop() | pio_encode_delay(d);
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_delay2] = pio_encode_nop() | pio_encode_delay(d);
  }
  else if (program == &pio_capture_1_div2_program)
  {
    // Wait for the current sync-exit F low half-cycle to end first so Edge 1 (+71.4 ns) and Edge 2 (+142.8 ns) are 1/2 pixel apart.
    // delay 0..15: 14M Edge 1 + (0..7) clk_sys; delay 16..31: 14M Edge 2 (+71.4 ns) + (0..7) clk_sys.
    bool skip_half = (delay >= 16);
    uint8_t d = ((uint8_t)delay & 0x0fu) >> 1;
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_delay] = pio_encode_nop() | pio_encode_delay(d);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_phase_skip_a] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_phase_skip_b] = skip_half ? pio_encode_wait_gpio(false, CAP_F_PIN) : pio_encode_nop();
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_phase_skip_c] = skip_half ? pio_encode_wait_gpio(true, CAP_F_PIN) : pio_encode_nop();
  }
  else if (active_capture_mode == CAP_MODE_RGBI)
  {
    // 7M RGBI: 0..15 samples +4..44 ns after falling F edge; 16..31 after rising F edge (+75..115 ns).
    // Cap d <= 9 (<= 15 cycles/loop) so a 14 MHz signal is never under-sampled before auto-detection switches modes.
    bool rising_edge = (delay >= 16);
    uint8_t d = (uint8_t)(((uint32_t)(delay & 0x0f) * 10u) >> 4);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_delay] = pio_encode_nop() | pio_encode_delay(d);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_low_1] = pio_encode_wait_gpio(rising_edge, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_high_1] = pio_encode_wait_gpio(!rising_edge, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_low_2] = pio_encode_wait_gpio(rising_edge, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_high_2] = pio_encode_wait_gpio(!rising_edge, CAP_F_PIN);
  }
  else
  {
    // 14M MONO has ~17..19 clk_sys cycles per pixel (cap delay at 0..7)
    uint8_t d = (uint8_t)delay >> 2;
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_delay] = pio_encode_nop() | pio_encode_delay(d);
  }

  return delay;
}

static inline void update_capture_sync_mask(bool video_sync_mode)
{
  capture_sync_mask = video_sync_mode ? (uint8_t)((1u << CAP_HS) | (1u << CAP_VS)) : (uint8_t)(1u << CAP_HS);
}

void set_pin_inversion_mask(uint8_t pin_inversion_mask)
{
  pin_inversion_mask &= PIN_INVERSION_MASK;
  settings.pin_inversion_mask = pin_inversion_mask;

  for (int i = CAP_PIN_D0; i < CAP_PIN_D0 + 7; i++)
  {
    gpio_set_inover(i, pin_inversion_mask & 1);
    pin_inversion_mask >>= 1;
  }
}

void set_video_sync_mode(bool video_sync_mode)
{
  settings.video_sync_mode = video_sync_mode;
  update_capture_sync_mask(video_sync_mode);
}

static inline void __attribute__((always_inline)) update_capture_mode_detection(void)
{
  freq_block_cnt++;
  if (freq_block_cnt < FREQ_DETECT_BLOCKS)
    return;

  uint32_t now_us = time_us_32();
  uint32_t dt_us = now_us - freq_window_start_us;
  freq_window_start_us = now_us;
  freq_block_cnt = 0;

  if (dt_us <= 100)
    return;

  uint32_t single_edge_dt_us = dt_us;
  if (program == &pio_capture_1_ddr_program)
    single_edge_dt_us = dt_us << 1;
  else if (program == &pio_capture_1_div2_program)
    single_edge_dt_us = dt_us >> 1;
  if (single_edge_dt_us == 0)
    return;

  measured_capture_freq_hz = hw_divider_u32_quotient_inlined(8192000u, single_edge_dt_us) * 1000u;
  capture_mode_t new_mode;
  if (single_edge_dt_us < FREQ_DETECT_THRESHOLD_14M_US)
    new_mode = settings.allow_512x192 ? CAP_MODE_MONO : CAP_MODE_RGBI_14M_DIV2;
  else if (single_edge_dt_us > FREQ_DETECT_THRESHOLD_3_5M_US)
    new_mode = CAP_MODE_RGBI_3_5M;
  else
    new_mode = CAP_MODE_RGBI;

  if (new_mode != active_capture_mode)
  {
    if (new_mode == candidate_mode)
    {
      if (++mode_confirm_cnt >= FREQ_DETECT_CONFIRM_COUNT)
      {
        detected_capture_mode = new_mode;
        mode_confirm_cnt = 0;
      }
    }
    else
    {
      candidate_mode = new_mode;
      mode_confirm_cnt = 1;
    }
  }
  else
  {
    mode_confirm_cnt = 0;
  }
}

// blank the unwritten tail of the line when the input line ends before the capture window is full,
// otherwise stale buffer data is shown at the right edge
static inline void __attribute__((always_inline)) capture_clear_line_tail(uint8_t *cap_buf8, int y, uint16_t buf_h, uint16_t buf_stride)
{
  if (cap_buf && (unsigned)y < buf_h)
  {
    uint8_t *line_end = &cap_buf[(y + 1) * buf_stride];
    while (cap_buf8 < line_end)
      *cap_buf8++ = 0;
  }
}

static inline void __attribute__((always_inline)) process_capture_rgbi(uint32_t cur_buf_idx)
{
  int x = cap_x_s;
  int y = cap_y_s;
  uint CS_idx = cap_CS_idx_s;
  uint8_t pix8 = cap_pix8_s;

  const int shX = frame_blend_active ? (settings.shX + cap_blend_shX_comp) : settings.shX;
  const int cap_w = rgbi_buf_w;
  const int shY = frame_blend_active ? (settings.shY + cap_blend_shY_comp) : settings.shY;
  const uint16_t buf_h = rgbi_buf_h;
  const uint16_t buf_stride = rgbi_buf_stride;
  const bool video_sync_mode = settings.video_sync_mode;
  const uint8_t sync_mask = capture_sync_mask;
  const uint32_t sync_mask32 = (uint32_t)sync_mask * 0x01010101u;

  uint8_t *cap_buf8 = cap_buf8_s;
  uint32_t *buf32 = (uint32_t *)cap_dma_buf[cur_buf_idx];
  uint32_t *const buf32_end = buf32 + (CAP_LINE_LENGTH / 4);

  while (buf32 < buf32_end)
  {
    uint32_t w = *buf32++;

    // Fast path: all 4 samples have sync inactive (active video)
    if ((w & sync_mask32) == sync_mask32)
    {
      CS_idx = 0;

      if (x <= -5 || x >= (cap_w - 1))
      {
        x += 4;
        continue;
      }

      if (x >= 0 && x <= (cap_w - 5))
      {
        if (cap_buf && (unsigned)y < buf_h)
        {
          if (x & 1)
          {
            cap_buf8[0] = (uint8_t)((w & 0x0fu) | ((w >> 4) & 0xf0u));
            cap_buf8[1] = (uint8_t)(((w >> 16) & 0x0fu) | ((w >> 20) & 0xf0u));
            cap_buf8 += 2;
          }
          else
          {
            cap_buf8[0] = (uint8_t)((pix8 & 0x0fu) | ((w << 4) & 0xf0u));
            cap_buf8[1] = (uint8_t)(((w >> 8) & 0x0fu) | ((w >> 12) & 0xf0u));
            cap_buf8 += 2;
            pix8 = (uint8_t)(w >> 24);
          }
        }
        x += 4;
        continue;
      }

      if (x == -1)
      {
        if (cap_buf && (unsigned)y < buf_h)
        {
          cap_buf8[0] = (uint8_t)((w & 0x0fu) | ((w >> 4) & 0xf0u));
          cap_buf8[1] = (uint8_t)(((w >> 16) & 0x0fu) | ((w >> 20) & 0xf0u));
          cap_buf8 += 2;
        }
        x += 4;
        continue;
      }
    }
    else if (!video_sync_mode && (w & 0x10101010u) == 0)
    {
      // Fast path: all 4 samples are inside composite sync pulse (H_SYNC or V_SYNC)
      if (CS_idx == 0)
        capture_clear_line_tail(cap_buf8, y, buf_h, buf_stride);

      x = -shX - 1;

      if (CS_idx <= h_sync_pulse_2 && (CS_idx + 4) > h_sync_pulse_2)
      {
        y++;

        if (y == 0)
          capture_mark_line0((uint32_t)(buf32_end - buf32) << 2, 7);

        if ((y >= 0) && (y < buf_h) && cap_buf)
          cap_buf8 = &cap_buf[y * buf_stride];
      }

      CS_idx += 4;

      if (CS_idx >= v_sync_pulse)
      {
        if (y >= 0)
        {
          if (frame_count > 10)
            cap_buf = get_v_buf_in();
          else if (frame_count == 5)
            clear_video_buffers();

          frame_count++;
        }

        y = -shY - 1;
      }

      continue;
    }
    else if (video_sync_mode && (w & 0x30303030u) == 0x20202020u)
    {
      // Fast path: separate H_SYNC pulse (HS == 0, VS == 1 for all 4 samples)
      if (CS_idx == 0)
        capture_clear_line_tail(cap_buf8, y, buf_h, buf_stride);

      x = -shX - 1;

      if (CS_idx <= h_sync_pulse_2 && (CS_idx + 4) > h_sync_pulse_2)
      {
        y++;

        if (y == 0)
          capture_mark_line0((uint32_t)(buf32_end - buf32) << 2, 7);

        if ((y >= 0) && (y < buf_h) && cap_buf)
          cap_buf8 = &cap_buf[y * buf_stride];
      }

      CS_idx += 4;
      continue;
    }
    else if (video_sync_mode && (w & 0x20202020u) == 0)
    {
      // Fast path: separate V_SYNC pulse (VS == 0 for all 4 samples)
      x = -shX - 1;
      CS_idx += 4;

      if (y >= 0)
      {
        if (frame_count > 10)
          cap_buf = get_v_buf_in();
        else if (frame_count == 5)
          clear_video_buffers();

        frame_count++;
      }

      y = -shY - 1;
      continue;
    }

    // Slow path: sync edge or active horizontal boundary transition
    for (int b = 0; b < 4; b++)
    {
      uint8_t val8 = (uint8_t)w;
      w >>= 8;

      x++;

      // Active video (sync inactive) is the common path; handle it first.
      if ((val8 & sync_mask) == sync_mask)
      {
        // Even sample: cache low nibble source and reset sync pulse counter.
        if ((x & 1) == 0)
        {
          CS_idx = 0;
          pix8 = val8;
          continue;
        }

        // Odd sample: pack two 4-bit pixels into one byte.
        if (cap_buf && (unsigned)x < (unsigned)cap_w && (unsigned)y < buf_h)
          *cap_buf8++ = (uint8_t)((pix8 & 0x0f) | (val8 << 4));

        continue;
      }

      // Active sync pulse (H_SYNC or V_SYNC).
      if (CS_idx == 0)
        capture_clear_line_tail(cap_buf8, y, buf_h, buf_stride);

      if (CS_idx == h_sync_pulse_2)
      {
        y++;

        if (y == 0)
          capture_mark_line0(((uint32_t)(buf32_end - buf32) << 2) + (uint32_t)(3 - b), 7);

        if ((y >= 0) && (y < buf_h) && cap_buf)
          cap_buf8 = &cap_buf[y * buf_stride];
      }

      CS_idx++;
      x = -shX - 1;

      if (!video_sync_mode)
      {
        if (CS_idx < v_sync_pulse)
          continue;
      }
      else if (val8 & (1u << CAP_VS))
        continue;

      if (y >= 0)
      {
        if (frame_count > 10)
          cap_buf = get_v_buf_in();
        else if (frame_count == 5)
          clear_video_buffers();

        frame_count++;
      }

      y = -shY - 1;
    }
  }

  cap_x_s = x;
  cap_y_s = y;
  cap_pix8_s = pix8;
  cap_buf8_s = cap_buf8;
  cap_CS_idx_s = CS_idx;
}

static inline void __attribute__((always_inline)) process_capture_mono(uint32_t cur_buf_idx)
{
  int x = cap_x_s;
  int y = cap_y_s;
  uint CS_idx = cap_CS_idx_s;
  uint16_t acc = cap_acc_s;
  uint8_t acc_bits = cap_acc_bits_s;
  uint8_t hs_high = cap_hs_high_s;

  const int shX = settings.shX_mono;
  const int shY = settings.shY_mono;
  const bool video_sync_mode = settings.video_sync_mode;
  const uint8_t sync_mask = capture_sync_mask;
  const uint32_t sync_mask32 = (uint32_t)sync_mask * 0x01010101u;

  uint8_t *cap_buf8 = cap_buf8_s;
  uint32_t *buf32 = (uint32_t *)cap_dma_buf[cur_buf_idx];
  uint32_t *const buf32_end = buf32 + (CAP_LINE_LENGTH / 4);

  while (buf32 < buf32_end)
  {
    uint32_t w = *buf32++;

    // Fast path: all 4 samples have sync inactive (no sync pulse in this word)
    if ((w & sync_mask32) == sync_mask32)
    {
      CS_idx = 0;
      hs_high = 2;

      if (x <= -5)
      {
        x += 4;
        continue;
      }

      if (x >= 0 && x <= (MONO_BUF_W - 5))
      {
        x += 4;
        if (cap_buf && (unsigned)y < MONO_BUF_H)
        {
          // Pack 4 mono bits (bit 0 of each byte) into 4-bit nibble (MSB = earliest pixel)
          uint32_t nibble = ((w & 0x01010101u) * 0x08040201u) >> 24;
          acc = (uint16_t)((acc << 4) | nibble);
          acc_bits += 4;
          if (acc_bits >= 8)
          {
            acc_bits -= 8;
            *cap_buf8++ = (uint8_t)(acc >> acc_bits);
          }
        }
        continue;
      }

      if (x >= MONO_BUF_W - 1)
      {
        x += 4;
        continue;
      }
    }
    else if (!video_sync_mode && (w & 0x10101010u) == 0)
    {
      // Fast path: all 4 samples are inside composite sync pulse (H_SYNC or V_SYNC)
      hs_high = 0;
      x = -shX - 1;
      acc = 0;
      acc_bits = 0;

      uint next_cs = CS_idx + 4;
      if (CS_idx <= h_sync_pulse_2 && next_cs > h_sync_pulse_2)
      {
        y++;
        if (y == 0)
          capture_mark_line0((uint32_t)(buf32_end - buf32) << 2, 14);
        if ((y >= 0) && (y < MONO_BUF_H) && cap_buf)
          cap_buf8 = &cap_buf[y * MONO_BUF_STRIDE];
      }

      if (next_cs >= v_sync_pulse)
      {
        if (y >= 0)
        {
          if (frame_count > 10)
            cap_buf = get_v_buf_in();
          else if (frame_count == 5)
            clear_video_buffers();

          frame_count++;
        }
        y = -shY - 1;
      }

      CS_idx = next_cs;
      continue;
    }
    else if (video_sync_mode && (w & 0x30303030u) == 0x20202020u)
    {
      // Fast path: separate H_SYNC pulse (HS == 0, VS == 1 for all 4 samples)
      hs_high = 0;
      x = -shX - 1;
      acc = 0;
      acc_bits = 0;

      uint next_cs = CS_idx + 4;
      if (CS_idx <= h_sync_pulse_2 && next_cs > h_sync_pulse_2)
      {
        y++;
        if (y == 0)
          capture_mark_line0((uint32_t)(buf32_end - buf32) << 2, 14);
        if ((y >= 0) && (y < MONO_BUF_H) && cap_buf)
          cap_buf8 = &cap_buf[y * MONO_BUF_STRIDE];
      }

      CS_idx = next_cs;
      continue;
    }
    else if (video_sync_mode && (w & 0x20202020u) == 0)
    {
      // Fast path: separate V_SYNC pulse (VS == 0 for all 4 samples)
      hs_high = 0;
      x = -shX - 1;
      acc = 0;
      acc_bits = 0;
      CS_idx += 4;

      if (y >= 0)
      {
        if (frame_count > 10)
          cap_buf = get_v_buf_in();
        else if (frame_count == 5)
          clear_video_buffers();

        frame_count++;
      }

      y = -shY - 1;
      continue;
    }

    // Slow path: sync pulse present, or crossing x = 0 / x = MONO_BUF_W boundary
    for (int b = 0; b < 4; b++)
    {
      uint8_t val8 = (uint8_t)w;
      w >>= 8;
      x++;

      if ((val8 & sync_mask) == sync_mask)
      {
        if (hs_high < 2)
          hs_high++;
        if (hs_high >= 2)
          CS_idx = 0;

        if (cap_buf && (unsigned)x < MONO_BUF_W && (unsigned)y < MONO_BUF_H)
        {
          acc = (uint16_t)((acc << 1) | (val8 & 1u));
          acc_bits++;
          if (acc_bits == 8)
          {
            *cap_buf8++ = (uint8_t)acc;
            acc_bits = 0;
          }
        }
        continue;
      }

      hs_high = 0;

      // Composite sync active pulse (H_SYNC or V_SYNC).
      if (CS_idx == h_sync_pulse_2)
      {
        y++;
        if (y == 0)
          capture_mark_line0(((uint32_t)(buf32_end - buf32) << 2) + (uint32_t)(3 - b), 14);

        if ((y >= 0) && (y < MONO_BUF_H) && cap_buf)
          cap_buf8 = &cap_buf[y * MONO_BUF_STRIDE];
      }

      CS_idx++;
      x = -shX - 1;
      acc = 0;
      acc_bits = 0;

      if (!video_sync_mode)
      {
        if (CS_idx < v_sync_pulse)
          continue;
      }
      else if (val8 & (1u << CAP_VS))
        continue;

      if (y >= 0)
      {
        if (frame_count > 10)
          cap_buf = get_v_buf_in();
        else if (frame_count == 5)
          clear_video_buffers();

        frame_count++;
      }

      y = -shY - 1;
    }
  }

  cap_x_s = x;
  cap_y_s = y;
  cap_acc_s = acc;
  cap_acc_bits_s = acc_bits;
  cap_hs_high_s = hs_high;
  cap_buf8_s = cap_buf8;
  cap_CS_idx_s = CS_idx;
}

void __attribute__((hot)) __not_in_flash_func(dma_handler_capture())
{
  dma_hw->ints1 = 1u << dma_ch1;

  uint32_t cur_buf_idx = cap_active_buf_idx % CAP_DMA_BUF_COUNT;
  cap_active_buf_idx++;

  update_capture_mode_detection();

  // Pause buffer writes while a mode transition is pending on Core 0
  if (capture_paused || detected_capture_mode != active_capture_mode)
    return;

  if (active_capture_mode == CAP_MODE_MONO)
    process_capture_mono(cur_buf_idx);
  else
    process_capture_rgbi(cur_buf_idx);
}

void start_capture()
{
  // Reset capture handler state (video buffers cleared later at frame_count == 5)
  cap_x_s = 0;
  cap_y_s = 0;
  cap_CS_idx_s = 0;
  cap_pix8_s = 0;
  cap_acc_s = 0;
  cap_acc_bits_s = 0;
  cap_hs_high_s = 0;
  cap_buf8_s = g_v_buf;
  cap_buf = NULL;
  cap_active_buf_idx = 0;
  frame_count = 0;
  cap_line0_start_us = 0;
  cap_frame_period_us = 0;

  freq_block_cnt = 0;
  freq_window_start_us = time_us_32();
  mode_confirm_cnt = 0;
  candidate_mode = active_capture_mode;

  update_capture_sync_mask(settings.video_sync_mode);

  // Effective capture rate is 7 MHz for both 3.5 MHz (dual-edge DDR) and 7 MHz RGBI, 14 MHz for MONO
  uint16_t freq_mhz = (active_capture_mode == CAP_MODE_MONO) ? 14 : 7;
  h_sync_pulse_2 = 3 * freq_mhz;
  v_sync_pulse = 16 * freq_mhz;

  // Compensate output centering shift when frame_blend_active shrinks the capture buffer
  // (h_margin / v_margin grow as rgbi_buf_w / rgbi_buf_h shrink relative to output mode).
  {
    video_mode_t vm = *(video_modes[get_effective_video_out_mode()]);
    uint16_t full_h_pairs = (uint16_t)(vm.h_visible_area / (vm.div * 4)) * 2;
    uint16_t base_target = (uint16_t)(7 * (ACTIVE_VIDEO_TIME / 2));

    uint16_t pairs_norm = (V_BUF_W / 2 < base_target) ? (V_BUF_W / 2) : base_target;
    int16_t h_marg_norm = (full_h_pairs - pairs_norm) / 2;
    if (h_marg_norm < 0)
      h_marg_norm = 0;

    uint16_t pairs_blend = (V_BUF_BLEND_W / 2 < base_target) ? (V_BUF_BLEND_W / 2) : base_target;
    int16_t h_marg_blend = (full_h_pairs - pairs_blend) / 2;
    if (h_marg_blend < 0)
      h_marg_blend = 0;

    // Each pair = 2 captured pixels
    cap_blend_shX_comp = (h_marg_blend - h_marg_norm) * 2;

    int16_t v_marg_norm = ((int16_t)((vm.v_visible_area - V_BUF_H * vm.div) / (vm.div * 2) + 0.5)) * vm.div;
    if (v_marg_norm < 0)
      v_marg_norm = 0;

    int16_t v_marg_blend = ((int16_t)((vm.v_visible_area - V_BUF_BLEND_H * vm.div) / (vm.div * 2) + 0.5)) * vm.div;
    if (v_marg_blend < 0)
      v_marg_blend = 0;

    cap_blend_shY_comp = (v_marg_blend - v_marg_norm) / vm.div;
  }

  uint8_t pin_inversion_mask = settings.pin_inversion_mask;

  // Configure capture GPIO pins (D0..D6: RGBI/mono data, HS, VS, F clock)
  for (int i = CAP_PIN_D0; i < CAP_PIN_D0 + 7; i++)
  {
    pio_gpio_init(PIO_CAP, i);
    gpio_set_input_hysteresis_enabled(i, true);
    gpio_set_inover(i, pin_inversion_mask & 1);
    pin_inversion_mask >>= 1;
  }

  // Initialize ring buffer address array
  for (int i = 0; i < CAP_DMA_BUF_COUNT; i++)
    cap_dma_buf_addr[i] = cap_dma_buf[i];

  // PIO initialization:
  // - 3.5 MHz RGBI -> dual-edge DDR (7 MHz stream)
  // - 14 MHz RGBI (/2) -> 1:2 divider (7 MHz stream)
  // - 7 MHz RGBI & 14 MHz MONO -> 1:1 single-edge
  pio_sm_config c = pio_get_default_sm_config();
  if (active_capture_mode == CAP_MODE_RGBI_3_5M)
    program = &pio_capture_1_ddr_program;
  else if (active_capture_mode == CAP_MODE_RGBI_14M_DIV2)
    program = &pio_capture_1_div2_program;
  else
    program = &pio_capture_1_div1_program;

  offset = pio_add_program(PIO_CAP, program);
  sm_config_set_wrap(&c, offset, offset + program->length - 1);

  // Patch CAP_F_PIN wait instructions
  if (program == &pio_capture_1_ddr_program)
  {
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_wait_f_low_1] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_wait_f_high_1] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_wait_f_low_2] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_ddr_offset_wait_f_high_2] = pio_encode_wait_gpio(true, CAP_F_PIN);
  }
  else if (program == &pio_capture_1_div2_program)
  {
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_low_1a] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_high_1a] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_low_1b] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_high_1b] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_low_2a] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_high_2a] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_low_2b] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div2_offset_wait_f_high_2b] = pio_encode_wait_gpio(true, CAP_F_PIN);
  }
  else
  {
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_low_1] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_high_1] = pio_encode_wait_gpio(true, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_low_2] = pio_encode_wait_gpio(false, CAP_F_PIN);
    PIO_CAP->instr_mem[offset + pio_capture_1_div1_offset_wait_f_high_2] = pio_encode_wait_gpio(true, CAP_F_PIN);
  }

  set_capture_delay(active_capture_mode == CAP_MODE_MONO ? settings.delay_mono : settings.delay);

  sm_config_set_in_pins(&c, CAP_PIN_D0);
  sm_config_set_jmp_pin(&c, CAP_HS_PIN);

  sm_config_set_in_shift(&c, true, false, 32); // 32-bit push with direct byte-order DMA reads
  sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
  sm_config_set_clkdiv_int_frac(&c, 1, 0);

  pio_sm_init(PIO_CAP, SM_CAP, offset, &c);
  pio_sm_set_enabled(PIO_CAP, SM_CAP, true);

  // DMA initialization
  dma_ch0 = dma_claim_unused_channel(true);
  dma_ch1 = dma_claim_unused_channel(true);

  dma_channel_config c0 = dma_channel_get_default_config(dma_ch0);
  channel_config_set_transfer_data_size(&c0, DMA_SIZE_32);
  channel_config_set_read_increment(&c0, false);
  channel_config_set_write_increment(&c0, true);
  channel_config_set_dreq(&c0, DREQ_PIO_CAP + SM_CAP);
  channel_config_set_chain_to(&c0, dma_ch1);

  dma_channel_configure(
      dma_ch0,
      &c0,
      cap_dma_buf[0],
      &PIO_CAP->rxf[SM_CAP],
      CAP_LINE_LENGTH / 4,
      false);

  dma_channel_config c1 = dma_channel_get_default_config(dma_ch1);
  channel_config_set_transfer_data_size(&c1, DMA_SIZE_32);
  channel_config_set_read_increment(&c1, true);
  channel_config_set_write_increment(&c1, false);
  channel_config_set_ring(&c1, false, 2 + CAP_DMA_BUF_COUNT_LOG2);
  channel_config_set_chain_to(&c1, dma_ch0);

  dma_channel_configure(
      dma_ch1,
      &c1,
      &dma_hw->ch[dma_ch0].write_addr,
      &cap_dma_buf_addr[1],
      1,
      false);

  dma_channel_set_irq1_enabled(dma_ch1, true);
  irq_set_exclusive_handler(DMA_IRQ_1, dma_handler_capture);
  irq_set_priority(DMA_IRQ_1, PICO_HIGHEST_IRQ_PRIORITY);
  irq_set_enabled(DMA_IRQ_1, true);

  capture_paused = false;
  __dmb();

  dma_channel_start(dma_ch0);
}

void stop_capture()
{
  irq_set_enabled(DMA_IRQ_1, false);
  irq_remove_handler(DMA_IRQ_1, dma_handler_capture);

  pio_sm_set_enabled(PIO_CAP, SM_CAP, false);
  pio_sm_init(PIO_CAP, SM_CAP, offset, NULL);
  pio_remove_program(PIO_CAP, program, offset);

  dma_channel_cleanup(dma_ch0);
  dma_channel_cleanup(dma_ch1);
  dma_channel_unclaim(dma_ch0);
  dma_channel_unclaim(dma_ch1);
}
