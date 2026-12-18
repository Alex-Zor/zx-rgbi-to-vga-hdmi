/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "g_config.h"
#include "options.h"
#include "v_buf.h"
#include "video_output.h"

extern settings_t settings;

typedef struct
{
  const char *osd;  // short name for the OSD
  const char *name; // name for the host
} option_name_t;

static const option_name_t out_type_names[] = {
    [DVI] = {"HDMI", "HDMI"},
    [VGA] = {"VGA", "VGA"},
};

static const option_name_t mode_names[] = {
    [MODE_640x480_60Hz] = {"640X480@60", "640x480 @60Hz"},
    [MODE_720x576_50Hz] = {"720X576@50", "720x576 @50Hz"},
    [MODE_800x600_60Hz] = {"800X600@60", "800x600 @60Hz"},
    [MODE_1024x768_60Hz_d3] = {"1024X768@60  D3", "1024x768 @60Hz (div 3)"},
    [MODE_1024x768_60Hz_d4] = {"1024X768@60  D4", "1024x768 @60Hz (div 4)"},
    [MODE_1280x1024_60Hz_d3] = {"1280X1024@60 D3", "1280x1024 @60Hz (div 3)"},
    [MODE_1280x1024_60Hz_d4] = {"1280X1024@60 D4", "1280x1024 @60Hz (div 4)"},
    [MODE_768x576_60Hz] = {"768X576@60", "768x576 @60Hz"},
};

// the video modes are shown by resolution, not in the order of video_out_mode_t
static const uint8_t mode_order[] = {
    MODE_640x480_60Hz,
    MODE_720x576_50Hz,
    MODE_768x576_60Hz,
    MODE_800x600_60Hz,
    MODE_1024x768_60Hz_d3,
    MODE_1024x768_60Hz_d4,
    MODE_1280x1024_60Hz_d3,
    MODE_1280x1024_60Hz_d4,
};

static const option_name_t frame_blend_names[] = {
    [FRAME_BLEND_OFF] = {"OFF", "off"},
    [FRAME_BLEND_MIX] = {"MIX", "mix"},
    [FRAME_BLEND_MIX_3_1] = {"MIX 3:1", "mix 3:1"},
    [FRAME_BLEND_LINES] = {"LINES", "lines"},
    [FRAME_BLEND_LINES_3_1] = {"LINES 3:1", "lines 3:1"},
    [FRAME_BLEND_DOTS] = {"DOTS", "dots"},
    [FRAME_BLEND_DOTS_3_1] = {"DOTS 3:1", "dots 3:1"},
    [FRAME_BLEND_PATTERN] = {"PATTERN", "phase pattern"},
};

static const option_name_t sync_mode_names[] = {
    {"COMPOSITE", "composite"},
    {"SEPARATE", "separate"},
};

static const option_name_t genlock_names[] = {
    [GENLOCK_CLOCK] = {"CLOCK", "pixel clock"},
    [GENLOCK_V_FRONT_PORCH] = {"V FRONT", "V front porch lines"},
    [GENLOCK_V_SYNC] = {"V SYNC", "V sync lines"},
    [GENLOCK_LAST_ACTIVE_LINE] = {"LAST LINE", "last active line"},
    [GENLOCK_OFF] = {"OFF", "off (frame repeat or skip)"},
};

// GENLOCK_CLOCK on DVI: the line length takes the place of the pixel clock
static const option_name_t genlock_line_length_name = {"LINE LEN", "line length"};

// GENLOCK_OFF is shown first: it works with the monitors that do not take a changing timing
static const uint8_t genlock_order[] = {
    GENLOCK_OFF,
    GENLOCK_CLOCK,
    GENLOCK_V_FRONT_PORCH,
    GENLOCK_V_SYNC,
    GENLOCK_LAST_ACTIVE_LINE,
};

static const option_name_t cap_mode_names[] = {
    [CAP_MODE_RGBI] = {"7M RGBI", "7 MHz RGBI"},
    [CAP_MODE_RGBI_3_5M] = {"3.5M RGBI", "3.5 MHz RGBI (DDR)"},
    [CAP_MODE_RGBI_14M_DIV2] = {"14M/2 RGBI", "14 MHz / 2 RGBI"},
    [CAP_MODE_MONO] = {"14M MONO", "14 MHz mono"},
};

static const struct
{
  const option_name_t *names;
  const uint8_t *order; // the order the choices are shown in, NULL: by value
  uint8_t count;
} lists[] = {
    [OPTIONS_OUT_TYPE] = {out_type_names, NULL, count_of(out_type_names)},
    [OPTIONS_MODE] = {mode_names, mode_order, count_of(mode_names)},
    [OPTIONS_FRAME_BLEND] = {frame_blend_names, NULL, count_of(frame_blend_names)},
    [OPTIONS_SYNC_MODE] = {sync_mode_names, NULL, count_of(sync_mode_names)},
    [OPTIONS_GENLOCK] = {genlock_names, genlock_order, count_of(genlock_names)},
    [OPTIONS_CAP_MODE] = {cap_mode_names, NULL, count_of(cap_mode_names)},
};

uint8_t option_count(options_t list)
{
  return lists[list].count;
}

uint8_t option_at(options_t list, uint8_t index)
{
  return lists[list].order ? lists[list].order[index] : index;
}

bool option_available(options_t list, uint8_t value)
{
  if (value >= lists[list].count)
    return false;

  switch (list)
  {
  case OPTIONS_MODE: // DVI has the first modes only, 720x576 on VGA is the scandoubler
    return (settings.video_out_type == DVI) ? (value <= VIDEO_MODE_DVI_MAX) : (value != MODE_720x576_50Hz);

  case OPTIONS_FRAME_BLEND:
    return frame_blend_shown(value) == value;

  default:
    return true;
  }
}

static const option_name_t *option_names(options_t list, uint8_t value)
{
  if (list == OPTIONS_GENLOCK && value == GENLOCK_CLOCK && settings.video_out_type == DVI)
    return &genlock_line_length_name;

  return &lists[list].names[(value < lists[list].count) ? value : 0];
}

const char *option_name(options_t list, uint8_t value)
{
  return option_names(list, value)->name;
}

const char *option_osd_name(options_t list, uint8_t value)
{
  return option_names(list, value)->osd;
}

uint8_t option_step(options_t list, uint8_t value, int8_t dir)
{
  int count = lists[list].count;
  int index = 0;

  for (int i = 0; i < count; i++)
    if (option_at(list, i) == value)
      index = i;

  for (int i = 0; i < count; i++)
  {
    index = (index + count + ((dir > 0) ? 1 : -1)) % count;

    if (option_available(list, option_at(list, index)))
      return option_at(list, index);
  }

  return value;
}

uint8_t frame_blend_shown(uint8_t mode)
{
  uint8_t mix = (mode == FRAME_BLEND_MIX_3_1 || mode == FRAME_BLEND_LINES_3_1 || mode == FRAME_BLEND_DOTS_3_1) ? FRAME_BLEND_MIX_3_1 : FRAME_BLEND_MIX;

  if (mode == FRAME_BLEND_OFF || mode > FRAME_BLEND_MAX)
    return FRAME_BLEND_OFF;

  if (active_video_output != VGA) // DVI mixes the two frames only
    return FRAME_BLEND_MIX;

  if (!scandoubler_active)
    return mix;

  // LINES and DOTS need both lines of a doubled pair, the scanlines take one of them
  if (settings.scanlines_mode && mode >= FRAME_BLEND_LINES && mode != FRAME_BLEND_PATTERN)
    return mix;

  return mode;
}

bool setting_unused(setting_t setting)
{
  switch (setting)
  {
  case SETTING_MODE: // the scandoubler always outputs 576p
  case SETTING_BUFFERING:
    return settings.scandoubler_mode;

  case SETTING_SCANLINES:
    if (settings.video_out_type != VGA)
      return true;
#ifdef SCANLINES_ENABLE_LOW_RES
    return false;
#else
  { // without it the scanlines need 3 or 4 output lines a captured line, or the scandoubler
    uint8_t div = video_modes[settings.video_out_mode]->div;
    return div != 3 && div != 4 && !settings.scandoubler_mode;
  }
#endif

  case SETTING_SCANDOUBLER_TIMING:
    return !settings.scandoubler_mode;

  case SETTING_FRAME_BLEND:
    return active_capture_mode == CAP_MODE_MONO;

  default:
    return false;
  }
}
