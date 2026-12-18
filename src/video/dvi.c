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
#include "dvi.h"
#include "video.pio.h"
#include "v_buf.h"
#include "vga.h"
#include "video_output.h"

#ifdef OSD_ENABLE
#include "osd.h"
#endif

extern settings_t settings;
extern volatile bool capture_active;

static int dma_ch0; // data line → conv PIO TX
static int dma_ch1; // control: reloads ch0 read addr, fires IRQ
static int dma_ch2; // out_data: reads palette data → sends to output PIO TX
static int dma_ch3; // set_addr: reads address from conv RX → sets ch2 read addr
static uint offset;
static uint offset_conv;

extern video_mode_t video_mode;
extern int16_t h_visible_area;
extern int16_t h_margin;
extern int16_t v_visible_area;
extern int16_t v_margin;

static uint32_t *v_out_dma_buf[2];
static uint32_t *v_out_dma_buf_alloc; // single contiguous allocation for both ping-pong buffers
static uint32_t *v_out_sync_hblank;   // pre-filled H-blank line (NO_SYNC + H_SYNC + NO_SYNC)
static uint32_t *v_out_sync_vsync;    // pre-filled V-sync line (V_SYNC + VH_SYNC + V_SYNC)

// A line starts with its H sync (after a lead of 0 or 2 front porch pixels that aligns the visible area to a DMA
// word of 4 pixels) and ends with the front porch, so a line made 4 pixels longer or shorter by the scandoubler
// genlock changes only the front porch. The buffers have room for 4 more pixels.
static uint16_t dvi_line_lead;  // front porch pixels before the H sync
static uint16_t dvi_line_words; // DMA words (4 pixels each) of a line
static uint16_t dvi_vis_words;  // DMA words before the visible area
static uint32_t dvi_dma_words;  // DMA words of a line the line DMA is set to

// ISR state (file-scope for reset in stop_dvi)
static uint16_t y = 0;
static uint16_t dvi_whole_frame = 525; // output frame length now (changed by the scandoubler genlock)
static int32_t dvi_target_lines = 525; // nominal frame length
static scandoubler_frame_t dvi_frame;  // the nominal frame and its genlock correction lines
static int32_t dvi_line_steps = 0;     // lines of this frame 4 pixels longer (< 0: shorter), line length genlock
static int32_t dvi_line_acc = 0;       // spreads those lines evenly over the frame
static int32_t dvi_step_sum = 0;       // line length corrections in the current trim window
static uint32_t dvi_step_frames = 0;   // frames in the current trim window
static uint8_t *scr_buffer = NULL;
static uint8_t *scr_buffer_prev = NULL;
static uint32_t active_buf_idx = 0;

static uint32_t pixels[256];
static uint8_t blend_map[256];
static uint32_t mono_dvi_lut[16];
// 4KB-aligned palette: 144 entries × 16 bytes (4 × uint32_t each)
// Each entry: {normal_lo, normal_hi, inverted_lo, inverted_hi}
// Entries 0-15: RGBI colors, 16-19: sync patterns, 20-23: mono pairs, 24-143: blended RGBI pairs
static uint32_t palette[144 * 4] __attribute__((aligned(4096)));
// sync pulse pattern indexes (after 16 color entries)
static const uint8_t NO_SYNC = 16;
static const uint8_t H_SYNC = 17;
static const uint8_t V_SYNC = 18;
static const uint8_t VH_SYNC = 19;
static const uint8_t MONO_BASE = 20;

static inline uint32_t *__attribute__((always_inline)) render_mono_dvi_bytes(uint32_t *line_buf, const uint8_t *scr_line, int byte_count)
{
  int x = 0;
  for (; (x + 4) <= byte_count; x += 4)
  {
    uint8_t b0 = *scr_line++;
    *line_buf++ = mono_dvi_lut[b0 >> 4];
    *line_buf++ = mono_dvi_lut[b0 & 0x0f];
    uint8_t b1 = *scr_line++;
    *line_buf++ = mono_dvi_lut[b1 >> 4];
    *line_buf++ = mono_dvi_lut[b1 & 0x0f];
    uint8_t b2 = *scr_line++;
    *line_buf++ = mono_dvi_lut[b2 >> 4];
    *line_buf++ = mono_dvi_lut[b2 & 0x0f];
    uint8_t b3 = *scr_line++;
    *line_buf++ = mono_dvi_lut[b3 >> 4];
    *line_buf++ = mono_dvi_lut[b3 & 0x0f];
  }
  for (; x < byte_count; x++)
  {
    uint8_t b = *scr_line++;
    *line_buf++ = mono_dvi_lut[b >> 4];
    *line_buf++ = mono_dvi_lut[b & 0x0f];
  }
  return line_buf;
}

static uint32_t *__attribute__((noinline)) __not_in_flash_func(render_rgbi_dvi_blend)(
    uint32_t *line_buf, const uint8_t *scr_curr, const uint8_t *scr_prev, int count)
{
  const uint8_t *map = blend_map;
  for (int i = 0; i < count; i++)
  {
    uint32_t bc = scr_curr[i];
    uint32_t bp = scr_prev[i];
    uint32_t hi = (bc & 0xf0u) | (bp >> 4);
    uint32_t lo = ((bc << 4) | (bp & 0x0fu)) & 0xffu;
    line_buf[i] = ((uint32_t)map[hi] << 8) | map[lo];
  }
  return line_buf + count;
}

static inline uint32_t *__attribute__((always_inline)) render_rgbi_dvi_span(
    uint32_t *line_buf, const uint8_t *scr_curr, const uint8_t *scr_prev, int count, bool blend)
{
  if (blend)
    return render_rgbi_dvi_blend(line_buf, scr_curr, scr_prev, count);

  int x = 0;
  for (; (x + 4) <= count; x += 4)
  {
    *line_buf++ = pixels[scr_curr[x]];
    *line_buf++ = pixels[scr_curr[x + 1]];
    *line_buf++ = pixels[scr_curr[x + 2]];
    *line_buf++ = pixels[scr_curr[x + 3]];
  }

  for (; x < count; x++)
    *line_buf++ = pixels[scr_curr[x]];

  return line_buf;
}

static inline uint8_t snap_tmds_zero_level(uint16_t avg)
{
  if (avg <= 50)
    return 16;
  if (avg <= 110)
    return 91;
  if (avg <= 152)
    return 136;
  if (avg <= 186)
    return 170;
  if (avg <= 220)
    return 201;
  return 239;
}

static uint64_t get_ser_diff_data(uint16_t dataR, uint16_t dataG, uint16_t dataB)
{
  uint64_t out64 = 0;

  for (int bit = 9; bit >= 0; bit--)
  {
    out64 <<= 6;

    if (bit == 4)
      out64 <<= 2;

    uint8_t bR = (dataR >> bit) & 1;
    uint8_t bG = (dataG >> bit) & 1;
    uint8_t bB = (dataB >> bit) & 1;

    bR = 2 - bR;
    bG = 2 - bG;
    bB = 2 - bB;

    out64 |= (bB << 4) | (bG << 2) | (bR << 0);
  }

  return out64;
}

// TMDS encoder
static uint tmds_encoder(uint8_t d8)
{
  int s1 = 0;

  for (int i = 0; i < 8; i++)
    s1 += (d8 & (1u << i)) ? 1 : 0;

  uint8_t xnor = ((s1 > 4) || ((s1 == 4) && ((d8 & 1) == 0))) ? 1 : 0;

  uint16_t d_out = d8 & 1;
  uint16_t qi = d_out;

  for (int i = 1; i < 8; i++)
  {
    d_out |= ((qi << 1) ^ (d8 & (1u << i))) ^ (xnor << i);
    qi = d_out & (1u << i);
  }

  d_out |= xnor ? (1u << 9) : (1u << 8);
  return d_out;
}

// Load a 32-bit value into PIO X register (SM must be stopped or idle)
static void pio_set_x(PIO pio, int sm, uint32_t v)
{
  uint instr_shift = pio_encode_in(pio_x, 4);
  uint instr_mov = pio_encode_mov(pio_x, pio_isr);

  for (int i = 0; i < 8; i++)
  {
    pio_sm_exec(pio, sm, pio_encode_set(pio_x, (v >> (i * 4)) & 0xf));
    pio_sm_exec(pio, sm, instr_shift);
  }

  pio_sm_exec(pio, sm, instr_mov);
}

// Scandoubler genlock, like the VGA one, but the TMDS clock cannot be trimmed (a fractional PIO divider would make
// it jitter by whole bits). GENLOCK_CLOCK holds the phase by the line length instead: the frame length stays
// constant, some lines are 4 pixels (4/27 us) longer or shorter. The other modes step the frame length by one line
// at the selected place when the phase error grows over one line. GENLOCK_OFF changes nothing: the capture buffers
// take the drift of the input (see get_v_buf_out_pair).
static inline void __attribute__((always_inline)) dvi_scandoubler_genlock_step(void)
{
  uint32_t period_us;
  int32_t err_us;

  if (!scandoubler_input_phase(&period_us, &err_us))
  {
    dvi_whole_frame = video_mode.whole_frame;
    dvi_target_lines = video_mode.whole_frame;
    dvi_line_steps = 0;
    return;
  }

  dvi_target_lines = scandoubler_nominal_lines(dvi_target_lines, period_us);

  if (settings.scandoubler_genlock_pos == GENLOCK_OFF)
  {
    scandoubler_stat_frame(err_us, period_us, dvi_target_lines);
    dvi_whole_frame = (uint16_t)dvi_target_lines;
    dvi_line_steps = 0;
    scandoubler_clock_trim = 0;
    return;
  }

  if (err_us > 512 || err_us < -512)
  {
    dvi_whole_frame = (uint16_t)scandoubler_relock_lines(dvi_target_lines, err_us);
    dvi_line_steps = 0;
    return;
  }

  scandoubler_stat_frame(err_us, period_us, dvi_target_lines);

  int32_t next_total = dvi_target_lines;
  int32_t max_steps = dvi_target_lines / 2;

  if (settings.scandoubler_genlock_pos == GENLOCK_CLOCK)
  {
    // half of the phase error is corrected each frame; the trim (the steady part) takes the average correction
    // of every 32 frames
    int32_t step = -err_us * 27 / 8;
    if (step > max_steps)
      step = max_steps;
    if (step < -max_steps)
      step = -max_steps;

    dvi_step_sum += step;
    if (++dvi_step_frames >= 32)
    {
      int32_t trim = scandoubler_clock_trim + dvi_step_sum / 32;
      if (trim > max_steps)
        trim = max_steps;
      if (trim < -max_steps)
        trim = -max_steps;
      scandoubler_clock_trim = trim;
      dvi_step_sum = 0;
      dvi_step_frames = 0;
    }

    dvi_line_steps = scandoubler_clock_trim + step;
  }
  else
  {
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

    dvi_line_steps = 0;
    scandoubler_clock_trim = 0; // no steady line length part here
  }

  dvi_whole_frame = (uint16_t)next_total;
}

static void __not_in_flash_func(dma_handler_dvi)()
{
  dma_hw->ints0 = 1u << dma_ch1;

  y++;

  if (y >= dvi_whole_frame)
  {
    y = 0;
    active_buf_idx = 0;
    if (scandoubler_active)
      dvi_scandoubler_genlock_step();
    scandoubler_frame_setup(&dvi_frame, dvi_whole_frame, dvi_target_lines);
    dvi_line_acc = 0;
  }

  // length of the line set up now (taken by the line DMA when it starts it): the longer or shorter lines of the
  // line length genlock are spread evenly over the frame
  uint32_t line_words = dvi_line_words;
  if (dvi_line_steps != 0)
  {
    dvi_line_acc += (dvi_line_steps > 0) ? dvi_line_steps : -dvi_line_steps;
    if (dvi_line_acc >= dvi_whole_frame)
    {
      dvi_line_acc -= dvi_whole_frame;
      line_words += (dvi_line_steps > 0) ? 1 : -1;
    }
  }

  // The line DMA is running: a TRANS_COUNT write in the cycle it counts a transfer loses that count, and the line
  // gets a word longer. So the length is written only when it changes, and right after a transfer (the next one
  // is a DMA word, 40 clk_sys cycles, away).
  if (line_words != dvi_dma_words)
  {
    dma_channel_hw_t *line_dma = dma_channel_hw_addr(dma_ch0);
    uint32_t left = line_dma->transfer_count;

    for (int i = 0; i < 64 && line_dma->transfer_count == left; i++)
      ;

    line_dma->transfer_count = line_words;
    dvi_dma_words = line_words;
  }

  uint16_t vy = scandoubler_frame_line(&dvi_frame, y);
  bool v_sync = (vy >= dvi_frame.v_sync_start && vy < (dvi_frame.v_sync_start + video_mode.v_sync_pulse));

  // the hidden output still takes the buffers on the last line, so the capture keeps going
  if (video_output_blank || (video_output_hidden && y != (dvi_whole_frame - 1)))
  {
    scr_buffer = NULL;
    scr_buffer_prev = NULL;
    dma_channel_set_read_addr(dma_ch1, v_sync ? &v_out_sync_vsync : &v_out_sync_hblank, false);
    return;
  }

  if (y == (dvi_whole_frame - 1))
  {
    get_v_buf_out_pair(&scr_buffer, &scr_buffer_prev);
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
    return;
  }

  if (vy < video_mode.v_visible_area)
  { // visible area — check vertical margins first (needed for 192-line mono mode)
    if (vy < v_margin || vy >= (v_visible_area + v_margin) || scr_buffer == NULL)
    {
      dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
      return;
    }

    if (!(vy & 1))
    {
      active_buf_idx++;

      if (scr_buffer != NULL)
      {
        uint16_t dy = (uint16_t)(vy - v_margin);
        uint16_t scaled_y = (video_mode.div == 2) ? (dy >> 1) : ((video_mode.div == 4) ? (dy >> 2) : (uint16_t)(((uint32_t)dy * 43691u) >> 17));
        uint32_t *line_buf = v_out_dma_buf[active_buf_idx & 1] + dvi_vis_words;

        if (active_capture_mode == CAP_MODE_MONO)
        {
          uint8_t *scr_line = &scr_buffer[scaled_y * MONO_BUF_STRIDE];
          int vis_bytes = h_visible_area / 4;

          for (int x = h_margin / 2; x--;)
            *line_buf++ = mono_dvi_lut[0];

#ifdef OSD_ENABLE
          bool osd_active = osd_state.visible && (scaled_y >= osd_mode.start_y && scaled_y < osd_mode.end_y);

          if (osd_active)
          {
            uint8_t *osd_line = &osd_buffer[(scaled_y - osd_mode.start_y) * (osd_mode.width / 2)];
            // Each pixels[*osd_line++] outputs 4 DVI pixels (2x OSD width).
            // So osd_mode.width / 2 (120) words cover osd_mode.width * 2 (480) pixels = 60 mono bytes.
            int mono_osd_bytes = osd_mode.width / 4;
            int pre_bytes = (vis_bytes - mono_osd_bytes) / 2;
            int post_bytes = vis_bytes - mono_osd_bytes - pre_bytes;

            if (!osd_mode.full_width)
              line_buf = render_mono_dvi_bytes(line_buf, scr_line, pre_bytes);
            else
              for (int x = pre_bytes * 2; x--;)
                *line_buf++ = mono_dvi_lut[0];

            scr_line += pre_bytes + mono_osd_bytes;

            for (int x = 0; x < osd_mode.width / 2; x++)
              *line_buf++ = pixels[*osd_line++];

            if (!osd_mode.full_width)
              line_buf = render_mono_dvi_bytes(line_buf, scr_line, post_bytes);
            else
              for (int x = post_bytes * 2; x--;)
                *line_buf++ = mono_dvi_lut[0];
          }
          else
#endif
          {
            line_buf = render_mono_dvi_bytes(line_buf, scr_line, vis_bytes);
          }

          for (int x = h_margin / 2; x--;)
            *line_buf++ = mono_dvi_lut[0];

          dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[active_buf_idx & 1], false);
          return;
        }

        uint32_t line_off = (uint32_t)scaled_y * rgbi_buf_stride;
        const uint8_t *scr_line = &scr_buffer[line_off];
        const uint8_t *scr_prev = &scr_buffer_prev[line_off];
        // the scandoubler blends with its 2 buffers, but the no signal screen is drawn into one only
        bool do_blend = (frame_blend_active || (scandoubler_blend_active && capture_active)) && (scr_buffer_prev != scr_buffer);

        for (int x = h_margin; x--;)
          *line_buf++ = pixels[0];

#ifdef OSD_ENABLE
        // check if OSD is visible and overlaps with current scaled scanline
        bool osd_active = osd_state.visible && (scaled_y >= osd_mode.start_y && scaled_y < osd_mode.end_y);

        if (osd_active)
        { // calculate OSD buffer line offset using scaled coordinates (2 pixels per byte)
          uint8_t *osd_line = &osd_buffer[(scaled_y - osd_mode.start_y) * (osd_mode.width / 2)];
          int pre_cnt = osd_mode.start_x;
          int osd_cnt = osd_mode.end_x - osd_mode.start_x;
          int post_cnt = h_visible_area - osd_mode.end_x;

          if (!osd_mode.full_width)
            line_buf = render_rgbi_dvi_span(line_buf, scr_line, scr_prev, pre_cnt, do_blend);
          else
            for (int x = pre_cnt; x--;)
              *line_buf++ = pixels[0];

          for (int x = 0; x < osd_cnt; x++)
            *line_buf++ = pixels[*osd_line++];

          if (!osd_mode.full_width)
            line_buf = render_rgbi_dvi_span(line_buf, scr_line + osd_mode.end_x, scr_prev + osd_mode.end_x, post_cnt, do_blend);
          else
            for (int x = post_cnt; x--;)
              *line_buf++ = pixels[0];
        }
        else
#endif
        {
          line_buf = render_rgbi_dvi_span(line_buf, scr_line, scr_prev, h_visible_area, do_blend);
        }

        for (int x = h_margin; x--;)
          *line_buf++ = pixels[0];
      }
    }

    dma_channel_set_read_addr(dma_ch1, &v_out_dma_buf[active_buf_idx & 1], false);
  }
  else if (v_sync)
  { // V sync — use pre-filled buffer
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_vsync, false);
  }
  else
  { // H blank (front/back porch) — use pre-filled buffer
    dma_channel_set_read_addr(dma_ch1, &v_out_sync_hblank, false);
  }
}

void start_dvi()
{
  int whole_line = video_mode.whole_line;
  int buf_len = whole_line + 4; // room for a line 4 pixels longer
  int h_back_porch = whole_line - video_mode.h_visible_area - video_mode.h_front_porch - video_mode.h_sync_pulse;

  set_sys_clock_khz(video_mode.sys_freq, true);
  sleep_ms(10);

  dvi_line_lead = (4 - ((video_mode.h_sync_pulse + h_back_porch) & 3)) & 3;
  dvi_line_words = whole_line / 4;
  dvi_dma_words = dvi_line_words;
  dvi_vis_words = (dvi_line_lead + video_mode.h_sync_pulse + h_back_porch) / 4;

  dvi_whole_frame = video_mode.whole_frame;
  dvi_target_lines = video_mode.whole_frame;
  dvi_line_steps = 0;
  dvi_line_acc = 0;
  dvi_step_sum = 0;
  dvi_step_frames = 0;
  scandoubler_stat_reset();
  scandoubler_frame_setup(&dvi_frame, dvi_whole_frame, dvi_target_lines);

  // pixels[] lookup: each input byte (2 packed 4-bit pixels) → 2 palette indices
  // byte order (LSB first): p1_color, p2_color (each palette entry has norm+inv)
  // pixels[]: byte (2 packed 4-bit pixels) → 2 palette indices
  for (int i = 0; i < 256; i++)
    pixels[i] = (uint32_t)(((i >> 4) << 8) | (i & 0x0f));

  // TMDS control character constants (negative polarity, per DVI spec)
  const uint16_t b0 = 0b1101010100; // CTRL_00 (no sync)
  const uint16_t b1 = 0b0010101011; // CTRL_01 (V sync)
  const uint16_t b2 = 0b0101010100; // CTRL_10 (H sync)
  const uint16_t b3 = 0b1010101011; // CTRL_11 (VH sync)

  // sync palette entries (norm_lo, norm_hi, norm_lo, norm_hi — no inversion for sync)
  uint64_t sync_val;
  sync_val = get_ser_diff_data(b0, b0, b3);
  palette[NO_SYNC * 4 + 0] = (uint32_t)(sync_val);
  palette[NO_SYNC * 4 + 1] = (uint32_t)(sync_val >> 32);
  palette[NO_SYNC * 4 + 2] = (uint32_t)(sync_val);
  palette[NO_SYNC * 4 + 3] = (uint32_t)(sync_val >> 32);
  sync_val = get_ser_diff_data(b0, b0, b2);
  palette[H_SYNC * 4 + 0] = (uint32_t)(sync_val);
  palette[H_SYNC * 4 + 1] = (uint32_t)(sync_val >> 32);
  palette[H_SYNC * 4 + 2] = (uint32_t)(sync_val);
  palette[H_SYNC * 4 + 3] = (uint32_t)(sync_val >> 32);
  sync_val = get_ser_diff_data(b0, b0, b1);
  palette[V_SYNC * 4 + 0] = (uint32_t)(sync_val);
  palette[V_SYNC * 4 + 1] = (uint32_t)(sync_val >> 32);
  palette[V_SYNC * 4 + 2] = (uint32_t)(sync_val);
  palette[V_SYNC * 4 + 3] = (uint32_t)(sync_val >> 32);
  sync_val = get_ser_diff_data(b0, b0, b0);
  palette[VH_SYNC * 4 + 0] = (uint32_t)(sync_val);
  palette[VH_SYNC * 4 + 1] = (uint32_t)(sync_val >> 32);
  palette[VH_SYNC * 4 + 2] = (uint32_t)(sync_val);
  palette[VH_SYNC * 4 + 3] = (uint32_t)(sync_val >> 32);

  // color palette: 16 entries × 16 bytes {norm_lo, norm_hi, inv_lo, inv_hi}
  // 16, 170, 239 all have exact zero TMDS disparity (5 ones, 5 zeros) and <=5-bit runs
  for (int c = 0; c < 16; c++)
  {
    uint8_t Y = (c >> 3) & 1;
    uint8_t R = ((c >> 2) & 1) ? (Y ? 239 : 170) : 16;
    uint8_t G = ((c >> 1) & 1) ? (Y ? 239 : 170) : 16;
    uint8_t B = ((c >> 0) & 1) ? (Y ? 239 : 170) : 16;
    uint64_t normal = get_ser_diff_data(tmds_encoder(R), tmds_encoder(G), tmds_encoder(B));
    uint64_t inverted = normal ^ 0x0003ffffffffffffl;
    palette[c * 4 + 0] = (uint32_t)(normal);
    palette[c * 4 + 1] = (uint32_t)(normal >> 32);
    palette[c * 4 + 2] = (uint32_t)(inverted);
    palette[c * 4 + 3] = (uint32_t)(inverted >> 32);
  }

  // mono 1:1 pixel-pair palette (entries 20..23): 16 and 239 both have exact zero TMDS disparity
  uint64_t mono_b_norm = get_ser_diff_data(tmds_encoder(16), tmds_encoder(16), tmds_encoder(16));
  uint64_t mono_b_inv = mono_b_norm ^ 0x0003ffffffffffffl;
  uint64_t mono_w_norm = get_ser_diff_data(tmds_encoder(239), tmds_encoder(239), tmds_encoder(239));
  uint64_t mono_w_inv = mono_w_norm ^ 0x0003ffffffffffffl;

  for (int p = 0; p < 4; p++)
  {
    uint64_t first = (p & 2) ? mono_w_norm : mono_b_norm;
    uint64_t second = (p & 1) ? mono_w_inv : mono_b_inv;
    palette[(MONO_BASE + p) * 4 + 0] = (uint32_t)(first);
    palette[(MONO_BASE + p) * 4 + 1] = (uint32_t)(first >> 32);
    palette[(MONO_BASE + p) * 4 + 2] = (uint32_t)(second);
    palette[(MONO_BASE + p) * 4 + 3] = (uint32_t)(second >> 32);
  }

  for (int n = 0; n < 16; n++)
  {
    uint8_t pair0 = ((n >> 3) & 1) * 2 + ((n >> 2) & 1);
    uint8_t pair1 = ((n >> 1) & 1) * 2 + ((n >> 0) & 1);
    mono_dvi_lut[n] = (uint32_t)(((MONO_BASE + pair1) << 8) | (MONO_BASE + pair0));
  }

  // RGBI 2-frame blend palette (entries 24..143) and symmetric 256-entry blend lookup map
  uint8_t next_blend_idx = 24;
  for (int c1 = 0; c1 < 16; c1++)
  {
    blend_map[(c1 << 4) | c1] = (uint8_t)c1;
    uint8_t Y1 = (c1 >> 3) & 1;
    uint8_t R1 = ((c1 >> 2) & 1) ? (Y1 ? 239 : 170) : 16;
    uint8_t G1 = ((c1 >> 1) & 1) ? (Y1 ? 239 : 170) : 16;
    uint8_t B1 = ((c1 >> 0) & 1) ? (Y1 ? 239 : 170) : 16;

    for (int c2 = c1 + 1; c2 < 16; c2++)
    {
      uint8_t Y2 = (c2 >> 3) & 1;
      uint8_t R2 = ((c2 >> 2) & 1) ? (Y2 ? 239 : 170) : 16;
      uint8_t G2 = ((c2 >> 1) & 1) ? (Y2 ? 239 : 170) : 16;
      uint8_t B2 = ((c2 >> 0) & 1) ? (Y2 ? 239 : 170) : 16;

      uint8_t R = snap_tmds_zero_level((uint16_t)(R1 + R2) >> 1);
      uint8_t G = snap_tmds_zero_level((uint16_t)(G1 + G2) >> 1);
      uint8_t B = snap_tmds_zero_level((uint16_t)(B1 + B2) >> 1);

      uint64_t normal = get_ser_diff_data(tmds_encoder(R), tmds_encoder(G), tmds_encoder(B));
      uint64_t inverted = normal ^ 0x0003ffffffffffffl;
      palette[next_blend_idx * 4 + 0] = (uint32_t)(normal);
      palette[next_blend_idx * 4 + 1] = (uint32_t)(normal >> 32);
      palette[next_blend_idx * 4 + 2] = (uint32_t)(inverted);
      palette[next_blend_idx * 4 + 3] = (uint32_t)(inverted >> 32);

      blend_map[(c1 << 4) | c2] = next_blend_idx;
      blend_map[(c2 << 4) | c1] = next_blend_idx;
      next_blend_idx++;
    }
  }

  // set DVI data pins
  for (int i = DVI_PIN_D0; i < DVI_PIN_D0 + 6; i++)
  {
    pio_gpio_init(PIO_DVI, i);
    gpio_set_drive_strength(i, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_slew_rate(i, GPIO_SLEW_RATE_FAST);
  }

  // set DVI clock pins
  for (int i = DVI_PIN_CLK0; i < DVI_PIN_CLK0 + 2; i++)
  {
    pio_gpio_init(PIO_DVI, i);
    gpio_set_drive_strength(i, GPIO_DRIVE_STRENGTH_12MA);
    gpio_set_slew_rate(i, GPIO_SLEW_RATE_FAST);
  }

  // allocate sync line buffers (pre-filled, never modified): lead, H sync, back porch, visible area, front porch
  v_out_sync_hblank = calloc(buf_len, sizeof(uint8_t));

  if (!v_out_sync_hblank)
    watchdog_reboot(0, 0, 0);

  memset((uint8_t *)v_out_sync_hblank, NO_SYNC, buf_len);
  memset((uint8_t *)v_out_sync_hblank + dvi_line_lead, H_SYNC, video_mode.h_sync_pulse);

  v_out_sync_vsync = calloc(buf_len, sizeof(uint8_t));

  if (!v_out_sync_vsync)
    watchdog_reboot(0, 0, 0);

  memset((uint8_t *)v_out_sync_vsync, V_SYNC, buf_len);
  memset((uint8_t *)v_out_sync_vsync + dvi_line_lead, VH_SYNC, video_mode.h_sync_pulse);

  // Ping-pong image line buffers as a single contiguous block
  v_out_dma_buf_alloc = calloc(buf_len * 2, sizeof(uint8_t));

  if (!v_out_dma_buf_alloc)
    watchdog_reboot(0, 0, 0);

  v_out_dma_buf[0] = v_out_dma_buf_alloc;
  v_out_dma_buf[1] = (uint32_t *)((uint8_t *)v_out_dma_buf_alloc + buf_len);
  memcpy((uint8_t *)v_out_dma_buf[0], (uint8_t *)v_out_sync_hblank, buf_len);
  memcpy((uint8_t *)v_out_dma_buf[1], (uint8_t *)v_out_sync_hblank, buf_len);

  // === Output PIO (SM0): TMDS serializer ===
  pio_sm_config c = pio_get_default_sm_config();

  offset = pio_add_program(PIO_DVI, &pio_dvi_program);
  sm_config_set_wrap(&c, offset, offset + pio_dvi_program.length - 1);

  sm_config_set_out_pins(&c, DVI_PIN_D0, 6);
  pio_sm_set_consecutive_pindirs(PIO_DVI, SM_DVI, DVI_PIN_D0, 6, true);

  pio_sm_set_pins_with_mask(PIO_DVI, SM_DVI, 3u << DVI_PIN_CLK0, 3u << DVI_PIN_CLK0);
  pio_sm_set_pindirs_with_mask(PIO_DVI, SM_DVI, 3u << DVI_PIN_CLK0, 3u << DVI_PIN_CLK0);

  sm_config_set_sideset_pins(&c, DVI_PIN_CLK0);
  sm_config_set_sideset(&c, 2, false, false);

  sm_config_set_out_shift(&c, true, true, 30);
  sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);

  pio_sm_init(PIO_DVI, SM_DVI, offset, &c);
  pio_sm_set_enabled(PIO_DVI, SM_DVI, true);

  // === Conv PIO (SM1): index → palette address converter ===
  pio_sm_config c_conv = pio_get_default_sm_config();

  offset_conv = pio_add_program(PIO_DVI, &pio_dvi_conv_program);
  sm_config_set_wrap(&c_conv, offset_conv, offset_conv + pio_dvi_conv_program.length - 1);
  sm_config_set_in_shift(&c_conv, true, false, 32);  // shift right, no autopush
  sm_config_set_out_shift(&c_conv, true, false, 32); // shift right, no autopull (explicit pull used)

  pio_sm_clear_fifos(PIO_DVI, SM_DVI_CONV);
  pio_sm_restart(PIO_DVI, SM_DVI_CONV);

  // load palette base address >> 12 into X register (4KB-aligned, 16-byte entries)
  pio_set_x(PIO_DVI, SM_DVI_CONV, ((uint32_t)palette) >> 12);

  pio_sm_init(PIO_DVI, SM_DVI_CONV, offset_conv, &c_conv);
  pio_sm_set_enabled(PIO_DVI, SM_DVI_CONV, true);

  // === DMA initialization (4 channels) ===
  dma_ch0 = dma_claim_unused_channel(true);
  dma_ch1 = dma_claim_unused_channel(true);
  dma_ch2 = dma_claim_unused_channel(true);
  dma_ch3 = dma_claim_unused_channel(true);

  // ch0: data line → conv PIO TX (feeds index buffer to converter)
  dma_channel_config c0 = dma_channel_get_default_config(dma_ch0);

  channel_config_set_transfer_data_size(&c0, DMA_SIZE_32);
  channel_config_set_read_increment(&c0, true);
  channel_config_set_write_increment(&c0, false);
  channel_config_set_high_priority(&c0, true);
  channel_config_set_dreq(&c0, DREQ_PIO_DVI + SM_DVI_CONV); // conv SM TX
  channel_config_set_chain_to(&c0, dma_ch1);

  dma_channel_configure(
      dma_ch0,
      &c0,
      &PIO_DVI->txf[SM_DVI_CONV], // write: conv PIO TX FIFO
      &v_out_dma_buf[0][0],       // read: index buffer
      dvi_line_words,             // transfer count: bytes / 4 (set per line by the ISR)
      false                       // don't start yet
  );

  // ch1: control — reloads ch0 read addr, fires IRQ
  dma_channel_config c1 = dma_channel_get_default_config(dma_ch1);

  channel_config_set_transfer_data_size(&c1, DMA_SIZE_32);
  channel_config_set_read_increment(&c1, false);
  channel_config_set_write_increment(&c1, false);
  channel_config_set_high_priority(&c1, true);
  channel_config_set_chain_to(&c1, dma_ch0);

  dma_channel_configure(
      dma_ch1,
      &c1,
      &dma_hw->ch[dma_ch0].read_addr, // write: ch0's read addr
      &v_out_dma_buf[0],              // read: pointer to buffer
      1,
      false // don't start yet
  );

  // ch2: out_data — reads palette entry → sends TMDS data to output PIO
  // NOTE: ch2 MUST be configured before ch3, because ch3 chains to ch2
  dma_channel_config c2 = dma_channel_get_default_config(dma_ch2);
  channel_config_set_transfer_data_size(&c2, DMA_SIZE_32);
  channel_config_set_read_increment(&c2, true);
  channel_config_set_write_increment(&c2, false);
  channel_config_set_high_priority(&c2, true);
  channel_config_set_dreq(&c2, DREQ_PIO_DVI + SM_DVI); // output SM TX
  channel_config_set_chain_to(&c2, dma_ch3);

  dma_channel_configure(
      dma_ch2,
      &c2,
      &PIO_DVI->txf[SM_DVI], // write: output PIO TX FIFO
      palette,               // read: palette (overwritten by ch3 each cycle)
      4,                     // 4 × uint32_t = 16 bytes per palette entry (norm + inv)
      false                  // don't start yet
  );

  // ch3: set_addr — reads palette address from conv RX → sets ch2 read addr
  dma_channel_config c3 = dma_channel_get_default_config(dma_ch3);
  channel_config_set_transfer_data_size(&c3, DMA_SIZE_32);
  channel_config_set_read_increment(&c3, false);
  channel_config_set_write_increment(&c3, false);
  channel_config_set_high_priority(&c3, true);
  channel_config_set_dreq(&c3, DREQ_PIO0_RX0 + SM_DVI_CONV); // conv SM RX
  channel_config_set_chain_to(&c3, dma_ch2);

  dma_channel_configure(
      dma_ch3,
      &c3,
      &dma_hw->ch[dma_ch2].read_addr, // write: ch2's read addr
      &PIO_DVI->rxf[SM_DVI_CONV],     // read: conv RX FIFO
      1,
      true // start immediately — ch2 is already configured
  );

  // IRQ setup
  dma_channel_set_irq0_enabled(dma_ch1, true);
  irq_set_exclusive_handler(DMA_IRQ_0, dma_handler_dvi);
  irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);
  irq_set_enabled(DMA_IRQ_0, true);

  bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS;
  // start the line DMA (ch3↔ch2 loop is already running)
  dma_channel_start(dma_ch0);
}

void stop_dvi()
{
  // disable IRQ first to prevent handlers from running during cleanup
  irq_set_enabled(DMA_IRQ_0, false);
  irq_remove_handler(DMA_IRQ_0, dma_handler_dvi);

  // reset ISR state for clean restart
  y = 0;
  dvi_whole_frame = 525;
  dvi_line_steps = 0;
  scr_buffer = NULL;
  scr_buffer_prev = NULL;
  active_buf_idx = 0;

  // stop output PIO (SM0)
  pio_sm_set_enabled(PIO_DVI, SM_DVI, false);
  pio_sm_init(PIO_DVI, SM_DVI, offset, NULL);
  pio_remove_program(PIO_DVI, &pio_dvi_program, offset);

  // stop conv PIO (SM1)
  pio_sm_set_enabled(PIO_DVI, SM_DVI_CONV, false);
  pio_sm_init(PIO_DVI, SM_DVI_CONV, offset_conv, NULL);
  pio_remove_program(PIO_DVI, &pio_dvi_conv_program, offset_conv);

  // cleanup and free all 4 DMA channels
  dma_channel_cleanup(dma_ch0);
  dma_channel_cleanup(dma_ch1);
  dma_channel_cleanup(dma_ch2);
  dma_channel_cleanup(dma_ch3);
  dma_channel_unclaim(dma_ch0);
  dma_channel_unclaim(dma_ch1);
  dma_channel_unclaim(dma_ch2);
  dma_channel_unclaim(dma_ch3);

  // free index buffers (single contiguous allocation)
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