/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include <stddef.h>

#include "hardware/flash.h"
#include "hardware/sync.h"

#include "g_config.h"
#include "settings.h"

extern volatile bool stop_core1;
extern volatile bool core1_inactive;
extern volatile bool restart_capture;

extern settings_t settings;

settings_t default_settings = {
    .video_out_type = VIDEO_OUT_TYPE_DEF,
    .video_out_mode = VIDEO_OUT_MODE_DEF,
    .scanlines_mode = false,
    .buffering_mode = true,
    .frame_blend = false,
    .scandoubler_mode = SCANDOUBLER_MODE_DEF,
    .video_sync_mode = VIDEO_SYNC_MODE_DEF,
    .allow_512x192 = ALLOW_512X192_DEF,
    .pin_inversion_mask = PIN_INVERSION_MASK_DEF,
    .delay = DELAY_DEF,
    .shX = shX_DEF,
    .shY = shY_DEF,
    .delay_mono = DELAY_MONO_DEF,
    .shX_mono = shX_MONO_DEF,
    .shY_mono = shY_MONO_DEF,
    .scandoubler_h_front_porch = SCANDOUBLER_H_FRONT_PORCH_DEF,
    .scandoubler_h_sync_pulse = SCANDOUBLER_H_SYNC_PULSE_DEF,
    .scandoubler_v_front_porch = SCANDOUBLER_V_FRONT_PORCH_DEF,
    .scandoubler_v_sync_pulse = SCANDOUBLER_V_SYNC_PULSE_DEF,
    .scandoubler_sync_polarity = SCANDOUBLER_SYNC_POLARITY_DEF,
    .scandoubler_genlock_pos = SCANDOUBLER_GENLOCK_POS_DEF,
    .crc = 0,
};

void check_settings(settings_t *settings)
{
  volatile uint8_t *raw_scanlines = (volatile uint8_t *)&settings->scanlines_mode;
  *raw_scanlines = (*raw_scanlines != 0) ? 1 : 0;

  volatile uint8_t *raw_buf = (volatile uint8_t *)&settings->buffering_mode;
  *raw_buf = (*raw_buf != 0) ? 1 : 0;

  volatile uint8_t *raw_blend = (volatile uint8_t *)&settings->frame_blend;
  *raw_blend = (*raw_blend != 0) ? 1 : 0;

  volatile uint8_t *raw_scandoubler = (volatile uint8_t *)&settings->scandoubler_mode;
  *raw_scandoubler = (*raw_scandoubler != 0) ? 1 : 0;

  volatile uint8_t *raw_sync = (volatile uint8_t *)&settings->video_sync_mode;
  *raw_sync = (*raw_sync != 0) ? 1 : 0;

  volatile uint8_t *raw_allow_512 = (volatile uint8_t *)&settings->allow_512x192;
  *raw_allow_512 = (*raw_allow_512 != 0) ? 1 : 0;

  settings->pin_inversion_mask &= PIN_INVERSION_MASK;

  if (settings->video_out_type > VIDEO_OUT_TYPE_MAX ||
      settings->video_out_type < VIDEO_OUT_TYPE_MIN)
    settings->video_out_type = VIDEO_OUT_TYPE_DEF;

  if (settings->video_out_mode > VIDEO_OUT_MODE_MAX ||
      (settings->video_out_type == DVI && settings->video_out_mode > VIDEO_MODE_DVI_MAX) || // DVI mode supports resolutions up to VIDEO_MODE_DVI_MAX
      settings->video_out_mode < VIDEO_OUT_MODE_MIN)
    settings->video_out_mode = VIDEO_OUT_MODE_DEF;

  if (settings->delay > DELAY_MAX ||
      settings->delay < DELAY_MIN)
    settings->delay = DELAY_DEF;

  if (settings->shX > shX_MAX ||
      settings->shX < shX_MIN)
    settings->shX = shX_DEF;

  if (settings->shY > shY_MAX ||
      settings->shY < shY_MIN)
    settings->shY = shY_DEF;

  if (settings->delay_mono > DELAY_MAX ||
      settings->delay_mono < DELAY_MIN)
    settings->delay_mono = DELAY_MONO_DEF;

  if (settings->shX_mono > shX_MONO_MAX ||
      settings->shX_mono < shX_MONO_MIN)
    settings->shX_mono = shX_MONO_DEF;

  if (settings->shY_mono > shY_MONO_MAX ||
      settings->shY_mono < shY_MONO_MIN)
    settings->shY_mono = shY_MONO_DEF;

  if (settings->scandoubler_h_front_porch > SCANDOUBLER_H_FRONT_PORCH_MAX ||
      settings->scandoubler_h_front_porch < SCANDOUBLER_H_FRONT_PORCH_MIN ||
      settings->scandoubler_h_sync_pulse > SCANDOUBLER_H_SYNC_PULSE_MAX ||
      settings->scandoubler_h_sync_pulse < SCANDOUBLER_H_SYNC_PULSE_MIN ||
      settings->scandoubler_h_front_porch + settings->scandoubler_h_sync_pulse > SCANDOUBLER_H_PORCH_SYNC_MAX)
  {
    settings->scandoubler_h_front_porch = SCANDOUBLER_H_FRONT_PORCH_DEF;
    settings->scandoubler_h_sync_pulse = SCANDOUBLER_H_SYNC_PULSE_DEF;
  }

  if (settings->scandoubler_v_front_porch > SCANDOUBLER_V_FRONT_PORCH_MAX ||
      settings->scandoubler_v_front_porch < SCANDOUBLER_V_FRONT_PORCH_MIN ||
      settings->scandoubler_v_sync_pulse > SCANDOUBLER_V_SYNC_PULSE_MAX ||
      settings->scandoubler_v_sync_pulse < SCANDOUBLER_V_SYNC_PULSE_MIN ||
      settings->scandoubler_v_front_porch + settings->scandoubler_v_sync_pulse > SCANDOUBLER_V_PORCH_SYNC_MAX)
  {
    settings->scandoubler_v_front_porch = SCANDOUBLER_V_FRONT_PORCH_DEF;
    settings->scandoubler_v_sync_pulse = SCANDOUBLER_V_SYNC_PULSE_DEF;
  }

  settings->scandoubler_sync_polarity &= SCANDOUBLER_SYNC_POLARITY_MASK;

  if (settings->scandoubler_genlock_pos > SCANDOUBLER_GENLOCK_POS_MAX ||
      settings->scandoubler_genlock_pos < SCANDOUBLER_GENLOCK_POS_MIN)
    settings->scandoubler_genlock_pos = SCANDOUBLER_GENLOCK_POS_DEF;

  settings->crc = calculate_settings_crc(settings);
}

void reset_settings_to_defaults(settings_t *settings)
{
  memcpy(settings, &default_settings, sizeof(settings_t));
  settings->crc = calculate_settings_crc(settings);
}

uint32_t calculate_settings_crc(const settings_t *settings)
{
  const uint8_t *data = (const uint8_t *)settings;
  // CRC covers all fields except the crc field itself (last 4 bytes)
  size_t len = offsetof(settings_t, crc);
  uint32_t crc = 0xFFFFFFFF;

  for (size_t i = 0; i < len; i++)
  {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++)
      crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
  }

  return ~crc;
}

void load_settings(settings_t *settings)
{
  const int *saved_settings = (const int *)(XIP_BASE + (PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE));

  memcpy(settings, saved_settings, sizeof(settings_t));

  if (settings->crc != calculate_settings_crc(settings))
  {
    reset_settings_to_defaults(settings);
    return;
  }

  check_settings(settings);
}

void save_settings(settings_t *settings)
{
  check_settings(settings);

  stop_core1 = true;

  __dmb();

  while (!core1_inactive)
    __dmb();

  uint32_t ints = save_and_disable_interrupts();

  flash_range_erase((PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE), FLASH_SECTOR_SIZE);
  flash_range_program((PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE), (uint8_t *)settings, FLASH_PAGE_SIZE);

  restore_interrupts_from_disabled(ints);

  // Force core 1 to re-enter the capture initialization path after flash save.
  restart_capture = true;

  __dmb();

  stop_core1 = false;
  core1_inactive = false;
}