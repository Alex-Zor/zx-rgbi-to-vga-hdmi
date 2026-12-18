/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "g_config.h"
#include "v_buf.h"
#include "rgb_capture.h"
#include "vga.h"
#include "hardware/sync.h"

extern settings_t settings;
extern volatile bool capture_active;

uint8_t *v_bufs[4] = {
    g_v_buf,
    g_v_buf + V_BUF_SZ,
    g_v_buf + (2 * V_BUF_SZ),
    g_v_buf + (2 * V_BUF_SZ),
};

// Active RGBI buffer dimensions (3x 416x304 normal, 4x 328x288 when frame_blend_active)
volatile uint16_t rgbi_buf_w = V_BUF_W;
volatile uint16_t rgbi_buf_h = V_BUF_H;
volatile uint16_t rgbi_buf_stride = V_BUF_STRIDE;
volatile uint32_t rgbi_buf_sz = V_BUF_SZ;
volatile bool frame_blend_active = false;
volatile bool scandoubler_active = false;
volatile bool scandoubler_blend_active = false; // scandoubler with frame blend: 2 full buffers, one per frame

// Scandoubler buffer being captured (the output shows it with no delay, the other one holds the previous frame)
static volatile uint8_t sc_buf_in_idx = 0;

// Scandoubler without genlock (GENLOCK_OFF): the output timing is constant, and the capture fills two buffers in
// turn. The output shows the frame being captured while the capture is far enough ahead of it, else the previous
// frame, so a frame is repeated or skipped when the input drifts by a whole frame.
#define SC_LEAD_MIN 16  // capture lines ahead of the output frame start; below it the previous frame is shown,
#define SC_LEAD_BACK 40 // and the frame being captured again from here up
#define SC_LINE_NONE (-1000)               // capture line before the first block of a frame is processed
static volatile uint32_t sc_in_seq = 0;    // odd while the capture changes its buffer
static volatile uint32_t sc_in_frames = 0; // frames captured into the two buffers
static uint8_t sc_out_behind = 0;          // the output shows the previous frame
static uint32_t sc_out_frame = 0;          // captured frame shown last

// the scandoubler capture fills two buffers in turn: for the frame blend, and without genlock
static inline bool sc_two_buffers(void)
{
  return scandoubler_blend_active || settings.scandoubler_genlock_pos == GENLOCK_OFF;
}

// Triple buffering state (when !frame_blend_active)
// buf_is_free[i]: true = buffer available for capture, false = buffer ready for display
volatile bool buf_is_free[] = {false, true, true};

volatile uint8_t v_buf_in_idx = 0;  // Buffer index for capture (written in ISR)
volatile uint8_t v_buf_out_idx = 0; // Buffer index for display

// Quad-buffer tracking state (when frame_blend_active)
static uint8_t blend_disp_prev = 0;
static uint8_t blend_disp_curr = 0;
static uint8_t blend_cap_latest = 0;
static uint8_t blend_cap_in = 0;
static uint8_t blend_valid_frames = 0;
static spin_lock_t *v_buf_lock = NULL;

bool buffering_mode = false;
bool first_frame = true;

// Optimized index increment for triple buffer (replaces expensive modulo)
static inline uint8_t next_buf_idx(uint8_t idx)
{
  return (idx == 2) ? 0 : idx + 1;
}

static inline spin_lock_t *get_v_buf_lock(void)
{
  if (!v_buf_lock)
    v_buf_lock = spin_lock_instance(spin_lock_claim_unused(true));
  return v_buf_lock;
}

void *__not_in_flash_func(get_v_buf_out)()
{
  if (scandoubler_active)
    return v_bufs[sc_buf_in_idx];

  if (!buffering_mode || first_frame)
    return v_bufs[0];

  // Try next buffer
  uint8_t next = next_buf_idx(v_buf_out_idx);

  __dmb();

  if (!buf_is_free[next]) // Buffer has fresh data
  {
    buf_is_free[v_buf_out_idx] = true; // Mark current as free for capture

    __dmb();

    v_buf_out_idx = next;
    return v_bufs[next];
  }

  // Try buffer after next
  next = next_buf_idx(next);
  if (!buf_is_free[next]) // Buffer has fresh data
  {
    buf_is_free[v_buf_out_idx] = true; // Mark current as free for capture

    __dmb();

    v_buf_out_idx = next;
    return v_bufs[next];
  }

  // No new buffer available, keep current
  return v_bufs[v_buf_out_idx];
}

void __not_in_flash_func(get_v_buf_out_pair)(uint8_t **curr_buf, uint8_t **prev_buf)
{
  if (scandoubler_active)
  {
    uint8_t idx = sc_buf_in_idx;

    if (settings.scandoubler_genlock_pos == GENLOCK_OFF && capture_active)
    {
      int cap_y;
      uint32_t frame;
      uint32_t seq;

      do
      { // the buffer, its capture line and the frame count as one state (see get_v_buf_in)
        seq = sc_in_seq;
        idx = sc_buf_in_idx;
        cap_y = cap_y_s;
        frame = sc_in_frames;
      } while ((seq & 1) || seq != sc_in_seq);

      if (sc_out_behind ? (cap_y >= SC_LEAD_BACK) : (cap_y < SC_LEAD_MIN))
        sc_out_behind ^= 1;

      // statistics: the same frame again is counted as a longer frame, a skipped one as a shorter frame
      frame -= sc_out_behind;
      if (frame == sc_out_frame)
        scandoubler_stat_longer++;
      else if (frame - sc_out_frame == 2)
        scandoubler_stat_shorter++;
      sc_out_frame = frame;

      idx ^= sc_out_behind;
    }
    else
      sc_out_behind = 0;

    *curr_buf = v_bufs[idx];
    *prev_buf = v_bufs[scandoubler_blend_active ? (idx ^ 1) : idx];
    return;
  }

  if (!frame_blend_active)
  {
    uint8_t *buf = (uint8_t *)get_v_buf_out();
    *curr_buf = buf;
    *prev_buf = buf;
    return;
  }

  uint32_t irq_state = spin_lock_blocking(get_v_buf_lock());

  if (blend_valid_frames == 0)
  {
    spin_unlock(v_buf_lock, irq_state);
    *curr_buf = v_bufs[0];
    *prev_buf = v_bufs[0];
    return;
  }

  uint8_t latest = blend_cap_latest;

  if (blend_valid_frames == 1)
  {
    blend_disp_curr = latest;
    blend_disp_prev = latest;
  }
  else if (latest != blend_disp_curr)
  {
    blend_disp_prev = blend_disp_curr;
    blend_disp_curr = latest;
  }

  *curr_buf = v_bufs[blend_disp_curr];
  *prev_buf = v_bufs[blend_disp_prev];

  spin_unlock(v_buf_lock, irq_state);
}

void *__not_in_flash_func(get_v_buf_in)()
{
  if (scandoubler_active)
  {
    if (sc_two_buffers())
    { // nothing of the new frame is captured yet: the capture stores its line only after a block is processed
      sc_in_seq++;
      sc_buf_in_idx ^= 1;
      sc_in_frames++;
      cap_y_s = SC_LINE_NONE;
      sc_in_seq++;
    }
    return v_bufs[sc_buf_in_idx];
  }

  if (frame_blend_active)
  {
    uint32_t irq_state = spin_lock_blocking(get_v_buf_lock());

    if (first_frame)
    {
      first_frame = false;
      blend_cap_in = 1;
      spin_unlock(v_buf_lock, irq_state);
      return v_bufs[1];
    }

    blend_cap_latest = blend_cap_in;
    if (blend_valid_frames < 2)
      blend_valid_frames++;

    uint8_t next = (uint8_t)((blend_cap_in + 1) & 3);
    for (int i = 0; i < 4; i++)
    {
      if (next != blend_disp_prev && next != blend_disp_curr && next != blend_cap_latest)
      {
        blend_cap_in = next;
        spin_unlock(v_buf_lock, irq_state);
        return v_bufs[next];
      }
      next = (uint8_t)((next + 1) & 3);
    }

    spin_unlock(v_buf_lock, irq_state);
    return NULL;
  }

  if (!buffering_mode)
    return v_bufs[0];

  first_frame = false;

  __dmb();

  buf_is_free[v_buf_in_idx] = false; // Mark current buffer as ready for display

  __dmb();

  // Find next free buffer for capture
  uint8_t next = next_buf_idx(v_buf_in_idx);
  if (buf_is_free[next]) // Buffer is free
  {
    v_buf_in_idx = next;
    return v_bufs[next];
  }

  // Try buffer after next
  next = next_buf_idx(next);
  if (buf_is_free[next]) // Buffer is free
  {
    v_buf_in_idx = next;
    return v_bufs[next];
  }

  // No free buffer available (display hasn't consumed any buffers yet)
  // This is normal during heavy load - capture will skip this frame
  return NULL;
}

// Buffer with the last captured frame for a host preview, without the side effects of get_v_buf_out()
void *get_v_buf_preview()
{
  if (scandoubler_active)
    return v_bufs[sc_two_buffers() ? (sc_buf_in_idx ^ 1) : sc_buf_in_idx];

  if (frame_blend_active)
    return v_bufs[blend_cap_latest];

  if (!buffering_mode || first_frame)
    return v_bufs[0];

  return v_bufs[v_buf_out_idx];
}

void set_buffering_mode(bool buf_mode)
{
  buffering_mode = buf_mode;
}

void set_scandoubler_mode(bool sc_mode)
{
  scandoubler_active = sc_mode;
}

void set_frame_blend_mode(bool blend_mode)
{
  // Claim spin lock outside ISRs so DMA handlers never call Flash spin_lock_claim_unused()
  get_v_buf_lock();

  bool rgbi_blend = blend_mode && (active_capture_mode != CAP_MODE_MONO);
  bool enable = rgbi_blend && !scandoubler_active;
  frame_blend_active = enable;
  scandoubler_blend_active = rgbi_blend && scandoubler_active;
  sc_buf_in_idx = 0;

  if (enable)
  {
    rgbi_buf_w = V_BUF_BLEND_W;
    rgbi_buf_h = V_BUF_BLEND_H;
    rgbi_buf_stride = V_BUF_BLEND_STRIDE;
    rgbi_buf_sz = V_BUF_BLEND_SZ;
    for (int i = 0; i < 4; i++)
      v_bufs[i] = g_v_buf + (i * V_BUF_BLEND_SZ);
  }
  else
  {
    rgbi_buf_w = V_BUF_W;
    rgbi_buf_h = V_BUF_H;
    rgbi_buf_stride = V_BUF_STRIDE;
    rgbi_buf_sz = V_BUF_SZ;
    for (int i = 0; i < 3; i++)
      v_bufs[i] = g_v_buf + (i * V_BUF_SZ);
    v_bufs[3] = v_bufs[2];
  }
}

void __not_in_flash_func(clear_video_buffers)()
{
  if (active_capture_mode == CAP_MODE_MONO)
  {
    for (int i = 0; i < 3; i++)
    {
      uint32_t *p = (uint32_t *)v_bufs[i];
      uint32_t *end = p + (MONO_BUF_SZ / 4);
      while (p + 4 <= end)
      {
        p[0] = 0;
        p[1] = 0;
        p[2] = 0;
        p[3] = 0;
        p += 4;
      }
      while (p < end)
        *p++ = 0;
    }
  }
  else
  {
    uint32_t *p = (uint32_t *)g_v_buf;
    uint32_t *end = p + ((3 * V_BUF_SZ) / 4);
    while (p + 4 <= end)
    {
      p[0] = 0;
      p[1] = 0;
      p[2] = 0;
      p[3] = 0;
      p += 4;
    }
    while (p < end)
      *p++ = 0;
  }

  // Reset buffer indices
  v_buf_in_idx = 0;
  v_buf_out_idx = 0;

  blend_disp_prev = 0;
  blend_disp_curr = 0;
  blend_cap_latest = 0;
  blend_cap_in = 0;
  blend_valid_frames = 0;

  // Initialize buffer states
  // Buffer 0: ready for display (capture will write here first)
  // Buffer 1, 2: free for capture
  buf_is_free[0] = false;
  buf_is_free[1] = true;
  buf_is_free[2] = true;

  first_frame = true;
}