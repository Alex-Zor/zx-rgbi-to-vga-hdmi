/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/watchdog.h"
#include "hardware/structs/bus_ctrl.h"

#include "g_config.h"
#include "vga.h"
#include "rgb_capture.h"
#include "video.pio.h"
#include "v_buf.h"
#include "video_output.h"

#ifdef OSD_ENABLE
#include "osd.h"
#endif

// RGB color patterns for RP2040 Zero
#define R_HIGH 0b00000011
#define R_LOW 0b00000010
#define G_HIGH 0b00001100
#define G_LOW 0b00001000
#define B_HIGH 0b00110000
#define B_LOW 0b00100000

extern settings_t settings;
extern volatile bool capture_active;

static int dma_ch0;
static int dma_ch1;
static uint offset;

extern video_mode_t video_mode;
extern int16_t h_visible_area;
extern int16_t h_margin;
extern int16_t v_visible_area;
extern int16_t v_margin;

static bool scanlines_mode = false;

static uint32_t *v_out_dma_buf[2];
static uint32_t *v_out_dma_buf_alloc; // single contiguous allocation for both ping-pong buffers
static uint32_t *v_out_sync_hblank;   // pre-filled H-blank line (H sync only)
static uint32_t *v_out_sync_vsync;    // pre-filled V-sync line (VH sync)

// ISR state (file-scope for reset in stop_vga)
static uint16_t y = 0;
static uint16_t vga_whole_frame = 525;
static int32_t scandoubler_target_lines = 625;
static scandoubler_frame_t vga_frame; // the nominal frame and its genlock correction lines
static uint32_t scandoubler_clkdiv_base_q8 = 5120; // PIO clock divider of the output mode, 8.8 fixed point
static uint32_t scandoubler_clkdiv_q8 = 5120;      // PIO clock divider set now
static uint32_t scandoubler_trim_frames = 0;       // frames in the current clock trim window
static int32_t scandoubler_trim_steps = 0;         // frame length (or clock) steps in the window: > 0 slower output
static uint8_t *scr_buffer = NULL;
static uint8_t *scr_buffer_prev = NULL;
static uint8_t vga_frame_blend = FRAME_BLEND_OFF; // frame blend of the frame being shown (frame_blend_t)
static uint16_t palette[256];
static uint8_t vga_blend_lut[256];     // MIX: half of each frame
static uint8_t vga_blend_lut_3_1[256]; // MIX 3:1: 3/4 of the new frame, 1/4 of the previous one
static uint32_t mono_vga_lut[16];

// scandoubler genlock statistics since the last output start
volatile uint32_t scandoubler_stat_frames = 0;  // frames with fine phase correction
volatile uint32_t scandoubler_stat_shorter = 0; // frames shortened by one line
volatile uint32_t scandoubler_stat_longer = 0;  // frames lengthened by one line
volatile uint32_t scandoubler_stat_relocks = 0; // coarse corrections (phase error > 512 us)
volatile int32_t scandoubler_stat_err_us = 0;   // last phase error
volatile int32_t scandoubler_stat_err_min_us = 0;
volatile int32_t scandoubler_stat_err_max_us = 0;
volatile uint32_t scandoubler_stat_period_us = 0;   // last input frame period
volatile int32_t scandoubler_stat_target_lines = 0; // nominal output frame length
volatile int32_t scandoubler_clock_trim = 0;        // pixel clock trim in 1/256 divider steps (> 0 slower)

static inline uint32_t *__attribute__((always_inline)) render_mono_vga_bytes(uint32_t *line_buf32, const uint8_t *scr_line, int byte_count)
{
  int x = 0;
  for (; (x + 4) <= byte_count; x += 4)
  {
    uint8_t b0 = *scr_line++;
    *line_buf32++ = mono_vga_lut[b0 >> 4];
    *line_buf32++ = mono_vga_lut[b0 & 0x0f];
    uint8_t b1 = *scr_line++;
    *line_buf32++ = mono_vga_lut[b1 >> 4];
    *line_buf32++ = mono_vga_lut[b1 & 0x0f];
    uint8_t b2 = *scr_line++;
    *line_buf32++ = mono_vga_lut[b2 >> 4];
    *line_buf32++ = mono_vga_lut[b2 & 0x0f];
    uint8_t b3 = *scr_line++;
    *line_buf32++ = mono_vga_lut[b3 >> 4];
    *line_buf32++ = mono_vga_lut[b3 & 0x0f];
  }
  for (; x < byte_count; x++)
  {
    uint8_t b = *scr_line++;
    *line_buf32++ = mono_vga_lut[b >> 4];
    *line_buf32++ = mono_vga_lut[b & 0x0f];
  }
  return line_buf32;
}

static inline uint16_t *__attribute__((always_inline)) render_rgbi_vga_span(
    uint16_t *line_buf, const uint8_t *scr_curr, const uint8_t *scr_prev, int count, uint8_t blend, bool odd_line)
{
  int x = 0;

  if (blend == FRAME_BLEND_PATTERN)
  {
    // monitor phase test: black and white pixel checkerboard instead of the image
    uint16_t dots = palette[odd_line ? 0x0f : 0xf0];
    for (; x < count; x++)
      *line_buf++ = dots;
    return line_buf;
  }

  if (blend == FRAME_BLEND_DOTS_3_1)
  {
    // 3:1 checkerboard: one pixel of each byte shows the new frame, the other one MIX with the previous frame
    // (the new pixel is mixed with itself); the next line swaps them
    uint8_t keep = odd_line ? 0x0f : 0xf0;
    for (; x < count; x++)
    {
      uint8_t bc = scr_curr[x];
      uint8_t bp = (uint8_t)((scr_prev[x] & ~keep) | (bc & keep));
      *line_buf++ = ((uint16_t)vga_blend_lut[(bc & 0xf0) | (bp >> 4)] << 8) | vga_blend_lut[((bc & 0x0f) << 4) | (bp & 0x0f)];
    }
    return line_buf;
  }

  if (blend == FRAME_BLEND_DOTS)
  {
    // checkerboard: one pixel of each byte from each frame (the next line takes the other ones)
    for (; x < count; x++)
      *line_buf++ = palette[(scr_curr[x] & 0xf0) | (scr_prev[x] & 0x0f)];
    return line_buf;
  }

  if (blend == FRAME_BLEND_MIX || blend == FRAME_BLEND_MIX_3_1)
  {
    const uint8_t *lut = (blend == FRAME_BLEND_MIX_3_1) ? vga_blend_lut_3_1 : vga_blend_lut;

    for (; (x + 2) <= count; x += 2)
    {
      uint8_t b0_c = scr_curr[x];
      uint8_t b0_p = scr_prev[x];
      *line_buf++ = ((uint16_t)lut[(b0_c & 0xf0) | (b0_p >> 4)] << 8) | lut[((b0_c & 0x0f) << 4) | (b0_p & 0x0f)];

      uint8_t b1_c = scr_curr[x + 1];
      uint8_t b1_p = scr_prev[x + 1];
      *line_buf++ = ((uint16_t)lut[(b1_c & 0xf0) | (b1_p >> 4)] << 8) | lut[((b1_c & 0x0f) << 4) | (b1_p & 0x0f)];
    }

    for (; x < count; x++)
    {
      uint8_t bc = scr_curr[x];
      uint8_t bp = scr_prev[x];
      *line_buf++ = ((uint16_t)lut[(bc & 0xf0) | (bp >> 4)] << 8) | lut[((bc & 0x0f) << 4) | (bp & 0x0f)];
    }
    return line_buf;
  }

  for (; (x + 4) <= count; x += 4)
  {
    *line_buf++ = palette[scr_curr[x]];
    *line_buf++ = palette[scr_curr[x + 1]];
    *line_buf++ = palette[scr_curr[x + 2]];
    *line_buf++ = palette[scr_curr[x + 3]];
  }

  for (; x < count; x++)
    *line_buf++ = palette[scr_curr[x]];

  return line_buf;
}

static inline uint8_t vga_quantize_avg(uint16_t avg)
{
  if (avg <= 41)
    return 0;
  if (avg <= 127)
    return 1;
  if (avg <= 214)
    return 2;
  return 3;
}

// DAC code (0..3) with the output level nearest to the given one (levels of the codes 0..3, rising)
static uint8_t vga_dac_nearest(float level, const float *dac_level)
{
  uint8_t code = 0;

  // the levels rise with the code: the nearest one is the last whose midpoint with the previous is not above
  for (uint8_t i = 1; i < 4; i++)
    if (level >= (dac_level[i - 1] + dac_level[i]) * 0.5f)
      code = i;

  return code;
}

// sets the pixel clock divider to the base plus trim (in 1/256 steps), written only when it changes
static inline void __attribute__((always_inline)) vga_scandoubler_set_clkdiv(int32_t trim)
{
  uint32_t clkdiv_q8 = scandoubler_clkdiv_base_q8 + trim;

  if (clkdiv_q8 == scandoubler_clkdiv_q8)
    return;

  scandoubler_clkdiv_q8 = clkdiv_q8;
  pio_sm_set_clkdiv_int_frac(PIO_VGA, SM_VGA, (uint16_t)(clkdiv_q8 >> 8), (uint8_t)(clkdiv_q8 & 0xff));
}

// constant pixel clock trim for the steady drift (crystal mismatch), so the frame length steps become rare;
// the trim changes at most once per window of several seconds, when the steps in the window exceed the limit
static inline void __attribute__((always_inline)) vga_scandoubler_clock_trim_step(int32_t step, int32_t limit)
{
  scandoubler_trim_steps += step;
  if (++scandoubler_trim_frames < (scandoubler_clkdiv_base_q8 >> 4))
    return;

  int32_t trim = scandoubler_clock_trim;
  if (scandoubler_trim_steps > limit && trim < 16) // limit +-16 steps (about +-0.3%)
    trim++;
  else if (scandoubler_trim_steps < -limit && trim > -16)
    trim--;
  scandoubler_clock_trim = trim;

  scandoubler_trim_frames = 0;
  scandoubler_trim_steps = 0;
}

// scandoubler genlock shared with the DVI output: the input frame period and the phase error of the output frame
// starting now; false when there is no input to lock to
bool __not_in_flash_func(scandoubler_input_phase)(uint32_t *period_us, int32_t *err_us)
{
  uint32_t now_us = time_us_32();
  uint32_t line0_us = cap_line0_start_us;
  uint32_t period = cap_frame_period_us;
  uint32_t age_us = now_us - line0_us;

  if (!capture_active || period < 15000u || period > 25000u || age_us > 45000u)
    return false;

  uint32_t mod_age = age_us;
  while (mod_age >= period)
    mod_age -= period;
  int32_t phase_us = (mod_age > (period >> 1))
                         ? ((int32_t)mod_age - (int32_t)period)
                         : (int32_t)mod_age;
  // Target: capture ~7.5 input lines (480 us) ahead of display line 0 so 2048-sample DMA bursts (<= 293 us) never cross VGA reads.
  *err_us = phase_us - 480;
  *period_us = period;
  return true;
}

// the nominal frame length: kept within half a line of the input period, so the per-frame drift stays below one line
int32_t __not_in_flash_func(scandoubler_nominal_lines)(int32_t lines, uint32_t period_us)
{
  int32_t diff_from_cur = (int32_t)period_us - (lines * 32);
  if (diff_from_cur > 16 || diff_from_cur < -16)
  {
    lines = (int32_t)((period_us + 16u) >> 5);
    if (lines < 602)
      lines = 602;
    if (lines > 660)
      lines = 660;
  }

  return lines;
}

// coarse correction of a phase error over 512 us: the frame length that moves the phase by up to 8 lines
int32_t __not_in_flash_func(scandoubler_relock_lines)(int32_t lines, int32_t err_us)
{
  int32_t line_corr = err_us / 32;
  if (line_corr > 8)
    line_corr = 8;
  if (line_corr < -8)
    line_corr = -8;
  int32_t next_total = lines - line_corr;
  if (next_total < 602)
    next_total = 602;
  if (next_total > 664)
    next_total = 664;
  scandoubler_stat_relocks++;
  return next_total;
}

void __not_in_flash_func(scandoubler_stat_frame)(int32_t err_us, uint32_t period_us, int32_t lines)
{
  scandoubler_stat_frames++;
  scandoubler_stat_err_us = err_us;
  if (scandoubler_stat_frames == 1 || err_us < scandoubler_stat_err_min_us)
    scandoubler_stat_err_min_us = err_us;
  if (scandoubler_stat_frames == 1 || err_us > scandoubler_stat_err_max_us)
    scandoubler_stat_err_max_us = err_us;
  scandoubler_stat_period_us = period_us;
  scandoubler_stat_target_lines = lines;
}

void scandoubler_stat_reset()
{
  scandoubler_stat_frames = 0;
  scandoubler_stat_shorter = 0;
  scandoubler_stat_longer = 0;
  scandoubler_stat_relocks = 0;
  scandoubler_stat_err_us = 0;
  scandoubler_stat_err_min_us = 0;
  scandoubler_stat_err_max_us = 0;
  scandoubler_stat_period_us = 0;
  scandoubler_stat_target_lines = 0;
  scandoubler_clock_trim = 0;
}

// sets the V sync position of the nominal frame (lines long) and the place of the genlock correction lines that
// make it whole_frame long
void __not_in_flash_func(scandoubler_frame_setup)(scandoubler_frame_t *frame, int32_t whole_frame, int32_t lines)
{
  // the nominal frame is lines long, its difference from the video mode goes to the front porch
  int16_t v_sync_start = video_mode.v_visible_area + video_mode.v_front_porch + lines - video_mode.whole_frame;
  if (v_sync_start < video_mode.v_visible_area)
    v_sync_start = video_mode.v_visible_area;

  int corr = whole_frame - lines;
  int removed = -corr;
  int ins_line;
  int rem_line;

  // lines removed beyond the limit come off the end of the frame (back porch)
  switch (settings.scandoubler_genlock_pos)
  {
  case GENLOCK_V_SYNC:
    if (removed > video_mode.v_sync_pulse - 1) // keep at least one V sync line
      removed = video_mode.v_sync_pulse - 1;
    ins_line = v_sync_start;
    rem_line = v_sync_start + video_mode.v_sync_pulse - removed;
    break;

  case GENLOCK_LAST_ACTIVE_LINE:
    ins_line = video_mode.v_visible_area - 1;
    rem_line = video_mode.v_visible_area - removed;
    break;

  default: // GENLOCK_V_FRONT_PORCH, GENLOCK_CLOCK (relock lines only), GENLOCK_OFF (no correction lines)
    if (removed > v_sync_start - video_mode.v_visible_area)
      removed = v_sync_start - video_mode.v_visible_area;
    ins_line = v_sync_start - 1;
    rem_line = v_sync_start - removed;
    break;
  }

  frame->v_sync_start = v_sync_start;
  frame->corr = (corr > 0) ? corr : -removed;
  frame->line = (corr > 0) ? ins_line : rem_line;
}

static inline void __attribute__((always_inline)) vga_scandoubler_genlock_step(void)
{
  uint32_t period_us;
  int32_t err_us;

  if (!scandoubler_input_phase(&period_us, &err_us))
  {
    vga_whole_frame = video_mode.whole_frame;
    scandoubler_target_lines = video_mode.whole_frame;
    vga_scandoubler_set_clkdiv(scandoubler_clock_trim);
    return;
  }

  scandoubler_target_lines = scandoubler_nominal_lines(scandoubler_target_lines, period_us);

  if (settings.scandoubler_genlock_pos == GENLOCK_OFF)
  { // constant frame and pixel clock: the capture buffers take the drift of the input (see get_v_buf_out_pair)
    scandoubler_stat_frame(err_us, period_us, scandoubler_target_lines);
    vga_whole_frame = (uint16_t)scandoubler_target_lines;
    scandoubler_clock_trim = 0;
    vga_scandoubler_set_clkdiv(0);
    return;
  }

  if (err_us > 512 || err_us < -512)
  {
    vga_whole_frame = (uint16_t)scandoubler_relock_lines(scandoubler_target_lines, err_us);
    vga_scandoubler_set_clkdiv(scandoubler_clock_trim);
    return;
  }

  scandoubler_stat_frame(err_us, period_us, scandoubler_target_lines);

  int32_t next_total = scandoubler_target_lines;

  if (settings.scandoubler_genlock_pos == GENLOCK_CLOCK)
  {
    // constant frame length: the phase is held by the pixel clock, at most 4 divider steps around the trim
    // (one 1/256 step moves the phase by about 4 us per frame); the trim follows the average step
    int32_t clock_step = -err_us / 8;
    if (clock_step > 4)
      clock_step = 4;
    if (clock_step < -4)
      clock_step = -4;

    vga_scandoubler_clock_trim_step(clock_step, (scandoubler_clkdiv_base_q8 >> 4) * 3 / 4);
    vga_scandoubler_set_clkdiv(scandoubler_clock_trim + clock_step);
  }
  else
  {
    // pixel clock is not changed frame by frame (no jitter): the steady drift is removed by the constant
    // clock trim, the remaining phase error is absorbed by one-line steps of the frame length
    if (err_us > 32)
    {
      next_total--;
      scandoubler_stat_shorter++;
    }
    else if (err_us < -32)
    {
      next_total++;
      scandoubler_stat_longer++;
    }

    // window of base_q8 / 16 frames: one 1/256 divider step changes the drift by target / 16 line steps,
    // the trim moves when the drift is over half of that
    vga_scandoubler_clock_trim_step(next_total - scandoubler_target_lines, scandoubler_target_lines >> 5);
    vga_scandoubler_set_clkdiv(scandoubler_clock_trim);
  }

  vga_whole_frame = (uint16_t)next_total;
}

static void __not_in_flash_func(dma_handler_vga)()
{
  dma_hw->ints0 = 1u << dma_ch1;

  y++;

  if (y >= vga_whole_frame)
  {
    y = 0;
    if (scandoubler_active)
      vga_scandoubler_genlock_step();
    scandoubler_frame_setup(&vga_frame, vga_whole_frame, scandoubler_target_lines);
    if (!video_output_blank)
      get_v_buf_out_pair(&scr_buffer, &scr_buffer_prev);

    // frame blend of this frame: the classic color mix, or with the scandoubler the selected way
    // (LINES and DOTS need both lines of a doubled pair, so with scanlines they fall back to MIX or MIX 3:1)
    uint8_t frame_blend = settings.frame_blend;
    bool frame_blend_3_1 = (frame_blend == FRAME_BLEND_MIX_3_1 || frame_blend == FRAME_BLEND_LINES_3_1 || frame_blend == FRAME_BLEND_DOTS_3_1);

    if (scandoubler_blend_active && frame_blend == FRAME_BLEND_PATTERN)
      vga_frame_blend = FRAME_BLEND_PATTERN; // shown with no signal too
    else if (scr_buffer_prev == scr_buffer)
      vga_frame_blend = FRAME_BLEND_OFF;
    else if (scandoubler_blend_active && !capture_active)
      vga_frame_blend = FRAME_BLEND_OFF; // the no signal screen is drawn into one buffer only
    else if (scandoubler_blend_active)
      vga_frame_blend = (scanlines_mode && settings.frame_blend >= FRAME_BLEND_LINES) ? (frame_blend_3_1 ? FRAME_BLEND_MIX_3_1 : FRAME_BLEND_MIX) : settings.frame_blend;
    else if (frame_blend_active)
      vga_frame_blend = frame_blend_3_1 ? FRAME_BLEND_MIX_3_1 : FRAME_BLEND_MIX;
    else
      vga_frame_blend = FRAME_BLEND_OFF;
  }

  // nominal frame line: the genlock correction lines repeat or skip nominal lines at the selected place
  uint16_t vy = scandoubler_frame_line(&vga_frame, y);

  if (video_output_blank || video_output_hidden)
  {
    scr_buffer = NULL;
    scr_buffer_prev = NULL;
    if (vy >= vga_frame.v_sync_start &&
        vy < (vga_frame.v_sync_start + video_mode.v_sync_pulse))
      dma_channel_set_read_addr(dma_ch1, &v_out_sync_vsync, false);
    else
      dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }

  if (vy >= video_mode.v_visible_area && vy < vga_frame.v_sync_start)
  {
    // vertical sync front porch
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }
  else if (vy >= vga_frame.v_sync_start && vy < (vga_frame.v_sync_start + video_mode.v_sync_pulse))
  {
    // vertical sync pulse
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_vsync, false);
    return;
  }
  else if (vy >= (vga_frame.v_sync_start + video_mode.v_sync_pulse) && vy < scandoubler_target_lines)
  {
    // vertical sync back porch
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }

  if (!(scr_buffer))
  {
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }

  // top and bottom black bars when the vertical size of the image is smaller than the vertical resolution of the screen
  if (vy < v_margin || vy >= (v_visible_area + v_margin))
  {
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }

  // image area
  uint8_t line;
  if (video_mode.div == 2)
    line = (uint8_t)(vy & 3);
  else if (video_mode.div == 4)
    line = (uint8_t)(vy & 7);
  else
  {
    uint32_t q6 = ((uint32_t)vy * 10923u) >> 16;
    line = (uint8_t)(vy - q6 * 6u);
  }

  switch (video_mode.div)
  {
  case 2:
#ifdef SCANLINES_ENABLE_LOW_RES
    if (scanlines_mode)
#else
    if (scanlines_mode && scandoubler_active)
#endif
    {
      if (line > 0)
        line++;

      if (line == 4)
        line++;
    }
    else if (line > 1)
      line++;

    break;

  case 3:
    if (!scanlines_mode && ((line == 2) || (line == 5)))
      line--;
    break;

  case 4:
    if (scanlines_mode)
    {
#ifdef SCANLINES_USE_THIN
      if (line > 1)
        line--;

      if (line >= 5)
        line--;
#else
      if (line > 2)
        line--;

      if (line == 6)
        line--;
#endif
    }
    else
    {
      if (line > 2)
        line--;

      if (line == 6)
        line--;

      if ((line == 2) || (line == 5))
        line--;
    }

    break;

  default:
    break;
  }

  // LINES, DOTS and PATTERN: both lines of a doubled pair are drawn, in alternate line buffers
  if (vga_frame_blend >= FRAME_BLEND_LINES)
    line = (vy & 1) ? 3 : 0;

  int active_buf_idx;

  switch (line)
  {
  case 0:
    active_buf_idx = 0;
    break;

  case 1:
    dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[0], false);
    return;

  case 2:
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;

  case 3:
    active_buf_idx = 1;
    break;

  case 4:
    dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[1], false);
    return;

  case 5:
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;

  default:
    return;
  }

  uint16_t dy = (uint16_t)(vy - v_margin);
  uint16_t scaled_y = (video_mode.div == 2) ? (dy >> 1) : ((video_mode.div == 4) ? (dy >> 2) : (uint16_t)(((uint32_t)dy * 43691u) >> 17)); // represents the line in the original captured image

  if (active_capture_mode == CAP_MODE_MONO)
  {
    uint8_t *scr_line = &scr_buffer[scaled_y * MONO_BUF_STRIDE];
    uint32_t *line_buf32 = (uint32_t *)v_out_dma_buf[active_buf_idx];
    int vis_bytes = h_visible_area / 4;

    for (int x = h_margin / 2; x--;)
      *line_buf32++ = mono_vga_lut[0];

#ifdef OSD_ENABLE
    bool osd_active = osd_state.visible && (scaled_y >= osd_mode.start_y && scaled_y < osd_mode.end_y);

    if (osd_active)
    {
      uint8_t *osd_line = &osd_buffer[(scaled_y - osd_mode.start_y) * (osd_mode.width / 2)];
      int pre_bytes = osd_mode.start_x / 4;
      int osd_bytes = (osd_mode.end_x - osd_mode.start_x) / 4;
      int post_bytes = vis_bytes - pre_bytes - osd_bytes;

      if (!osd_mode.full_width)
        line_buf32 = render_mono_vga_bytes(line_buf32, scr_line, pre_bytes);
      else
        for (int x = pre_bytes * 2; x--;)
          *line_buf32++ = mono_vga_lut[0];

      scr_line += pre_bytes + osd_bytes;

      uint16_t *line_buf16 = (uint16_t *)line_buf32;
      for (int x = osd_mode.start_x; x < osd_mode.end_x; x++)
        *line_buf16++ = palette[*osd_line++];
      line_buf32 = (uint32_t *)line_buf16;

      if (!osd_mode.full_width)
        line_buf32 = render_mono_vga_bytes(line_buf32, scr_line, post_bytes);
      else
        for (int x = post_bytes * 2; x--;)
          *line_buf32++ = mono_vga_lut[0];
    }
    else
#endif
    {
      line_buf32 = render_mono_vga_bytes(line_buf32, scr_line, vis_bytes);
    }

    for (int x = h_margin / 2; x--;)
      *line_buf32++ = mono_vga_lut[0];

    dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[active_buf_idx], false);
    return;
  }

  uint32_t line_off = (uint32_t)scaled_y * rgbi_buf_stride;
  const uint8_t *scr_line = &scr_buffer[line_off];
  const uint8_t *scr_prev = &scr_buffer_prev[line_off];
  uint8_t do_blend = vga_frame_blend;
  bool odd_line = (vy & 1);

  // LINES 3:1: the first line of a doubled pair shows the new frame, the second one MIX
  if (do_blend == FRAME_BLEND_LINES_3_1)
    do_blend = odd_line ? FRAME_BLEND_MIX : FRAME_BLEND_OFF;

  // the second line of a doubled pair shows the previous frame (LINES) or the other half of the checkerboard (DOTS)
  if ((do_blend == FRAME_BLEND_LINES || do_blend == FRAME_BLEND_DOTS) && odd_line)
  {
    const uint8_t *scr_tmp = scr_line;
    scr_line = scr_prev;
    scr_prev = scr_tmp;
  }

  uint16_t *line_buf = (uint16_t *)v_out_dma_buf[active_buf_idx];

  // left margin
  for (int x = h_margin; x--;)
    *line_buf++ = palette[0];

#ifdef OSD_ENABLE
  // main image area with OSD compositing
  bool osd_active = osd_state.visible && (scaled_y >= osd_mode.start_y && scaled_y < osd_mode.end_y);

  if (osd_active)
  { // calculate OSD buffer line offset using scaled coordinates (2 pixels per byte)
    uint8_t *osd_line = &osd_buffer[(scaled_y - osd_mode.start_y) * (osd_mode.width / 2)];
    int pre_cnt = osd_mode.start_x;
    int osd_cnt = osd_mode.end_x - osd_mode.start_x;
    int post_cnt = h_visible_area - osd_mode.end_x;

    if (!osd_mode.full_width)
      line_buf = render_rgbi_vga_span(line_buf, scr_line, scr_prev, pre_cnt, do_blend, odd_line);
    else
      for (int x = pre_cnt; x--;)
        *line_buf++ = palette[0];

    for (int x = 0; x < osd_cnt; x++)
      *line_buf++ = palette[*osd_line++];

    if (!osd_mode.full_width)
      line_buf = render_rgbi_vga_span(line_buf, scr_line + osd_mode.end_x, scr_prev + osd_mode.end_x, post_cnt, do_blend, odd_line);
    else
      for (int x = post_cnt; x--;)
        *line_buf++ = palette[0];
  }
  else
#endif
  {
    line_buf = render_rgbi_vga_span(line_buf, scr_line, scr_prev, h_visible_area, do_blend, odd_line);
  }

  // right margin
  for (int x = h_margin; x--;)
    *line_buf++ = palette[0];

  dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[active_buf_idx], false);
}

void set_vga_scanlines_mode(bool sl_mode)
{
  scanlines_mode = sl_mode;
}

void start_vga()
{
  uint8_t h_div = (active_capture_mode == CAP_MODE_MONO) ? ((video_mode.h_visible_area >= 1024) ? 2 : 1) : video_mode.div;
  uint16_t vga_whole_line = (active_capture_mode == CAP_MODE_MONO && h_div == 2 && (video_mode.whole_line & 7)) ? 1688 : video_mode.whole_line;
  uint16_t vga_h_vis = (active_capture_mode == CAP_MODE_MONO && h_div == 2) ? ((video_mode.h_visible_area + 7) & ~7) : video_mode.h_visible_area;
  int whole_line = vga_whole_line / h_div;
  int h_sync_pulse_front = (vga_h_vis + video_mode.h_front_porch) / h_div;
  int h_sync_pulse = ((active_capture_mode == CAP_MODE_MONO && h_div == 2) ? ((video_mode.h_sync_pulse + 1) & ~1) : video_mode.h_sync_pulse) / h_div;

  set_sys_clock_khz(video_mode.sys_freq, true);
  sleep_ms(10);

  vga_whole_frame = video_mode.whole_frame;
  scandoubler_target_lines = video_mode.whole_frame;
  scandoubler_stat_reset();
  scandoubler_trim_frames = 0;
  scandoubler_trim_steps = 0;
  scandoubler_frame_setup(&vga_frame, vga_whole_frame, scandoubler_target_lines);

  // sync pulse patterns (positive polarity)
  static const uint8_t NO_SYNC = 0b00000000;
  static const uint8_t H_SYNC = 0b01000000;
  static const uint8_t V_SYNC = 0b10000000;
  static const uint8_t VH_SYNC = 0b11000000;

  // mono 4-pixel lookup table (MSB = earliest pixel)
  uint8_t mono_black = (uint8_t)(NO_SYNC ^ video_mode.sync_polarity);
  uint8_t mono_white = (uint8_t)((R_HIGH | G_HIGH | B_HIGH) ^ video_mode.sync_polarity);
  for (int n = 0; n < 16; n++)
  {
    uint32_t p0 = (n & 8) ? mono_white : mono_black;
    uint32_t p1 = (n & 4) ? mono_white : mono_black;
    uint32_t p2 = (n & 2) ? mono_white : mono_black;
    uint32_t p3 = (n & 1) ? mono_white : mono_black;
    mono_vga_lut[n] = p0 | (p1 << 8) | (p2 << 16) | (p3 << 24);
  }

  // palette initialization
  for (int i = 0; i < 16; i++)
  {
    uint8_t Yi = (i >> 3) & 1;
    uint8_t Ri = ((i >> 2) & 1) ? (Yi ? R_HIGH : R_LOW) : 0;
    uint8_t Gi = ((i >> 1) & 1) ? (Yi ? G_HIGH : G_LOW) : 0;
    uint8_t Bi = ((i >> 0) & 1) ? (Yi ? B_HIGH : B_LOW) : 0;

    for (int j = 0; j < 16; j++)
    {
      uint8_t Yj = (j >> 3) & 1;
      uint8_t Rj = ((j >> 2) & 1) ? (Yj ? R_HIGH : R_LOW) : 0;
      uint8_t Gj = ((j >> 1) & 1) ? (Yj ? G_HIGH : G_LOW) : 0;
      uint8_t Bj = ((j >> 0) & 1) ? (Yj ? B_HIGH : B_LOW) : 0;

      palette[(i * 16) + j] = ((uint16_t)(Ri | Gi | Bi | (NO_SYNC ^ video_mode.sync_polarity)) << 8) | (Rj | Gj | Bj | (NO_SYNC ^ video_mode.sync_polarity));
    }
  }

  // VGA 2-frame blend LUT (quantized to 2-bit-per-channel resistor DAC levels: 0, 82, 173, 255)
  for (int c1 = 0; c1 < 16; c1++)
  {
    uint8_t Y1 = (c1 >> 3) & 1;
    uint16_t R1 = ((c1 >> 2) & 1) ? (Y1 ? 255 : 173) : 0;
    uint16_t G1 = ((c1 >> 1) & 1) ? (Y1 ? 255 : 173) : 0;
    uint16_t B1 = ((c1 >> 0) & 1) ? (Y1 ? 255 : 173) : 0;

    for (int c2 = 0; c2 < 16; c2++)
    {
      uint8_t Y2 = (c2 >> 3) & 1;
      uint16_t R2 = ((c2 >> 2) & 1) ? (Y2 ? 255 : 173) : 0;
      uint16_t G2 = ((c2 >> 1) & 1) ? (Y2 ? 255 : 173) : 0;
      uint16_t B2 = ((c2 >> 0) & 1) ? (Y2 ? 255 : 173) : 0;

      uint8_t rl = vga_quantize_avg((R1 + R2) >> 1);
      uint8_t gl = vga_quantize_avg((G1 + G2) >> 1);
      uint8_t bl = vga_quantize_avg((B1 + B2) >> 1);
      vga_blend_lut[(c1 << 4) | c2] = (uint8_t)((rl << 0) | (gl << 2) | (bl << 4) | (0 ^ video_mode.sync_polarity));
    }
  }

  // VGA MIX 3:1 LUT: the nearest DAC level to 3/4 of the new and 1/4 of the previous color; the levels of
  // the codes 0..3 come from the two channel resistors into the 75 Ohm monitor input (normal: 2, bright: 3)
  float g_high = 1.0f / VGA_DAC_R_HIGH_BIT;
  float g_low = 1.0f / VGA_DAC_R_LOW_BIT;
  float g_all = g_high + g_low + 1.0f / 75;
  const float dac_level[4] = {0.0f, g_low / g_all, g_high / g_all, (g_high + g_low) / g_all};

  for (int c1 = 0; c1 < 16; c1++) // new frame
  {
    float y1 = dac_level[((c1 >> 3) & 1) ? 3 : 2];

    for (int c2 = 0; c2 < 16; c2++) // previous frame
    {
      float y2 = dac_level[((c2 >> 3) & 1) ? 3 : 2];
      uint8_t mix = 0;

      for (int ch = 0; ch < 3; ch++) // B, G, R bits of RGBI, DAC codes at bits 4, 2, 0
      {
        float l1 = ((c1 >> ch) & 1) ? y1 : 0.0f;
        float l2 = ((c2 >> ch) & 1) ? y2 : 0.0f;
        mix |= (uint8_t)(vga_dac_nearest(l1 * 0.75f + l2 * 0.25f, dac_level) << (4 - ch * 2));
      }

      vga_blend_lut_3_1[(c1 << 4) | c2] = (uint8_t)(mix | (0 ^ video_mode.sync_polarity));
    }
  }

  // set VGA pins
  for (int i = VGA_PIN_D0; i < VGA_PIN_D0 + 8; i++)
  {
    pio_gpio_init(PIO_VGA, i);
    gpio_set_drive_strength(i, GPIO_DRIVE_STRENGTH_4MA);
    gpio_set_slew_rate(i, GPIO_SLEW_RATE_SLOW);
  }

  // allocate sync line buffers (pre-filled, never modified)
  v_out_sync_hblank = calloc(whole_line, sizeof(uint8_t));

  if (!v_out_sync_hblank)
    watchdog_reboot(0, 0, 0);

  memset((uint8_t *)v_out_sync_hblank, (NO_SYNC ^ video_mode.sync_polarity), whole_line);
  memset((uint8_t *)v_out_sync_hblank + h_sync_pulse_front, (H_SYNC ^ video_mode.sync_polarity), h_sync_pulse);

  v_out_sync_vsync = calloc(whole_line, sizeof(uint8_t));

  if (!v_out_sync_vsync)
    watchdog_reboot(0, 0, 0);

  memset((uint8_t *)v_out_sync_vsync, (V_SYNC ^ video_mode.sync_polarity), whole_line);
  memset((uint8_t *)v_out_sync_vsync + h_sync_pulse_front, (VH_SYNC ^ video_mode.sync_polarity), h_sync_pulse);

  // Ping-pong image line buffers as a single contiguous block
  v_out_dma_buf_alloc = calloc(whole_line * 2, sizeof(uint8_t));

  if (!v_out_dma_buf_alloc)
    watchdog_reboot(0, 0, 0);

  v_out_dma_buf[0] = v_out_dma_buf_alloc;
  v_out_dma_buf[1] = (uint32_t *)((uint8_t *)v_out_dma_buf_alloc + whole_line);
  memcpy((uint8_t *)v_out_dma_buf[0], (uint8_t *)v_out_sync_hblank, whole_line);
  memcpy((uint8_t *)v_out_dma_buf[1], (uint8_t *)v_out_sync_hblank, whole_line);

  // PIO initialization
  pio_sm_config c = pio_get_default_sm_config();

  // PIO program load
  offset = pio_add_program(PIO_VGA, &pio_vga_program);
  sm_config_set_wrap(&c, offset, offset + pio_vga_program.length - 1);

  sm_config_set_out_pins(&c, VGA_PIN_D0, 8);
  pio_sm_set_consecutive_pindirs(PIO_VGA, SM_VGA, VGA_PIN_D0, 8, true);

  sm_config_set_out_shift(&c, true, true, 32);
  sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);

  sm_config_set_clkdiv(&c, ((float)clock_get_hz(clk_sys) * h_div) / video_mode.pixel_freq);

  pio_sm_init(PIO_VGA, SM_VGA, offset, &c);
  scandoubler_clkdiv_base_q8 = PIO_VGA->sm[SM_VGA].clkdiv >> PIO_SM0_CLKDIV_FRAC_LSB; // clock trim base
  scandoubler_clkdiv_q8 = scandoubler_clkdiv_base_q8;
  pio_sm_set_enabled(PIO_VGA, SM_VGA, true);

  // === DMA initialization (2 channels) ===
  dma_ch0 = dma_claim_unused_channel(true);
  dma_ch1 = dma_claim_unused_channel(true);

  // ch0: data line → output PIO TX
  dma_channel_config c0 = dma_channel_get_default_config(dma_ch0);

  channel_config_set_transfer_data_size(&c0, DMA_SIZE_32);
  channel_config_set_read_increment(&c0, true);
  channel_config_set_write_increment(&c0, false);
  channel_config_set_dreq(&c0, DREQ_PIO_VGA + SM_VGA);
  channel_config_set_chain_to(&c0, dma_ch1); // chain to control channel

  dma_channel_configure(
      dma_ch0,
      &c0,
      &PIO_VGA->txf[SM_VGA], // write address
      v_out_sync_hblank,     // read address
      whole_line / 4,        //
      false                  // don't start yet
  );

  // ch1: control — reloads ch0 read addr, fires IRQ
  dma_channel_config c1 = dma_channel_get_default_config(dma_ch1);

  channel_config_set_transfer_data_size(&c1, DMA_SIZE_32);
  channel_config_set_read_increment(&c1, false);
  channel_config_set_write_increment(&c1, false);
  channel_config_set_chain_to(&c1, dma_ch0);

  dma_channel_configure(
      dma_ch1,
      &c1,
      &dma_hw->ch[dma_ch0].read_addr, // write: ch0's read addr
      &v_out_sync_hblank,             // read: pointer to buffer
      1,                              //
      false                           // don't start yet
  );
  // IRQ setup
  dma_channel_set_irq0_enabled(dma_ch1, true);

  // configure the processor to run dma_handler_vga() when DMA IRQ 0 is asserted
  irq_set_exclusive_handler(DMA_IRQ_0, dma_handler_vga);
  irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);
  irq_set_enabled(DMA_IRQ_0, true);

  bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS;

  dma_channel_start(dma_ch0);
}

void stop_vga()
{
  // disable IRQ first to prevent handlers from running during cleanup
  irq_set_enabled(DMA_IRQ_0, false);
  irq_remove_handler(DMA_IRQ_0, dma_handler_vga);

  // reset ISR state for clean restart
  y = 0;
  vga_whole_frame = 525;
  scr_buffer = NULL;
  scr_buffer_prev = NULL;

  // stop PIO
  pio_sm_set_enabled(PIO_VGA, SM_VGA, false);
  pio_sm_init(PIO_VGA, SM_VGA, offset, NULL);
  pio_remove_program(PIO_VGA, &pio_vga_program, offset);

  // cleanup and free DMA channels
  dma_channel_cleanup(dma_ch0);
  dma_channel_cleanup(dma_ch1);
  dma_channel_unclaim(dma_ch0);
  dma_channel_unclaim(dma_ch1);

  // free image buffers (single contiguous allocation)
  if (v_out_dma_buf_alloc != NULL)
  {
    free(v_out_dma_buf_alloc);
    v_out_dma_buf_alloc = NULL;
  }

  v_out_dma_buf[0] = NULL;
  v_out_dma_buf[1] = NULL;

  // free sync buffers
  if (v_out_sync_hblank != NULL)
  {
    free(v_out_sync_hblank);
    v_out_sync_hblank = NULL;
  }

  if (v_out_sync_vsync != NULL)
  {
    free(v_out_sync_vsync);
    v_out_sync_vsync = NULL;
  }
}