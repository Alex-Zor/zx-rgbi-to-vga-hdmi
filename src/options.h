#pragma once

// Choices of the list settings and what the settings do now, in one place for the OSD menu and for the serial
// protocol (the web page asks the board instead of keeping its own lists)

typedef enum options_t
{
  OPTIONS_OUT_TYPE,    // video_out_type_t
  OPTIONS_MODE,        // video_out_mode_t
  OPTIONS_FRAME_BLEND, // frame_blend_t
  OPTIONS_SYNC_MODE,   // video sync: 0 composite, 1 separate
  OPTIONS_GENLOCK,     // genlock_pos_t
  OPTIONS_CAP_MODE,    // capture_mode_t (detected, not set)
} options_t;

uint8_t option_count(options_t list);
uint8_t option_at(options_t list, uint8_t index);               // the choices in the order they are shown
bool option_available(options_t list, uint8_t value);           // can be chosen with the current output
const char *option_name(options_t list, uint8_t value);         // for the host
const char *option_osd_name(options_t list, uint8_t value);     // short, for the OSD
uint8_t option_step(options_t list, uint8_t value, int8_t dir); // next (dir > 0) or previous available choice

// frame blend the output really does for a stored mode: the modes it cannot do fall back to MIX or MIX 3:1
uint8_t frame_blend_shown(uint8_t mode);

// settings that have no effect now: dimmed in the OSD menu and on the web page
typedef enum setting_t
{
  SETTING_MODE,
  SETTING_SCANLINES,
  SETTING_SCANDOUBLER_TIMING, // scandoubler sync timing and genlock
  SETTING_BUFFERING,
  SETTING_FRAME_BLEND,
} setting_t;

bool setting_unused(setting_t setting);
