/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "pico/stdio.h"
#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "hardware/watchdog.h"

#include "g_config.h"
#include "serial_menu.h"
#include "rgb_capture.h"
#include "settings.h"
#include "v_buf.h"
#include "video_output.h"
#include "vga.h"

#ifdef SERIAL_MENU_ENABLE // Compile serial menu code only if enabled in the configuration

// External variables that need to be accessed
extern settings_t settings;
extern video_out_type_t active_video_output;
extern volatile bool restart_capture;

void print_byte_hex(uint8_t byte)
{
    printf("%02X", byte);
}

uint32_t string_to_int(const char *value)
{
    char *end;
    long val = strtol(value, &end, 10);
    return (value == end) ? 0 : (uint32_t)val;
}

// Machine protocol for host tools (e.g. a Web Serial page), one line per command, ended with '\n':
//   $get                 settings and status as key=value lines
//   $set <key> <value>   change a setting the way the menu keys do (video_off 1: black output for a faster
//                        $frame, not saved, back on 2 s after the last $frame)
//   $save                save settings to flash
//   $frame [full]        the next captured picture: a "$frame <cap_mode> <width> <height> <stride> <frame_count>"
//                        line, then the lines changed since the last $frame (all of them with "full"),
//                        see print_serial_frame; RGBI 2 pixels a byte (low nibble first, bits IRGB), mono 8 (MSB first)
// The reply ends with a "$ok" or "$err" line. Commands are accepted in and out of the menu.
static void print_serial_command_values()
{
    bool is_mono = (active_capture_mode == CAP_MODE_MONO);

    printf("fw=%s\n", FW_VERSION);
    printf("out_type=%d\n", settings.video_out_type);
    printf("mode=%d\n", settings.video_out_mode);
    printf("scanlines=%d\n", settings.scanlines_mode ? 1 : 0);
    printf("buffering=%d\n", settings.buffering_mode ? 1 : 0);
    printf("scandoubler=%d\n", settings.scandoubler_mode ? 1 : 0);
    printf("frame_blend=%d\n", settings.frame_blend);
    printf("sync_mode=%d\n", settings.video_sync_mode ? 1 : 0);
    printf("allow_512x192=%d\n", settings.allow_512x192 ? 1 : 0);
    printf("pin_inv=%d\n", settings.pin_inversion_mask);
    printf("delay=%d\n", is_mono ? settings.delay_mono : settings.delay);
    printf("x_offset=%d\n", is_mono ? shX_MONO_MAX - settings.shX_mono : shX_MAX - settings.shX);
    printf("x_offset_max=%d\n", is_mono ? shX_MONO_MAX : shX_MAX);
    printf("y_offset=%d\n", is_mono ? settings.shY_mono : settings.shY);
    printf("y_offset_max=%d\n", is_mono ? shY_MONO_MAX : shY_MAX);
    printf("sd_h_front_porch=%d\n", settings.scandoubler_h_front_porch);
    printf("sd_h_sync=%d\n", settings.scandoubler_h_sync_pulse);
    printf("sd_h_negative=%d\n", (settings.scandoubler_sync_polarity & 0b01000000) ? 1 : 0);
    printf("sd_v_front_porch=%d\n", settings.scandoubler_v_front_porch);
    printf("sd_v_sync=%d\n", settings.scandoubler_v_sync_pulse);
    printf("sd_v_negative=%d\n", (settings.scandoubler_sync_polarity & 0b10000000) ? 1 : 0);
    printf("sd_genlock_pos=%d\n", settings.scandoubler_genlock_pos);
    printf("video_off=%d\n", video_output_hidden ? 1 : 0);
    printf("cap_mode=%d\n", active_capture_mode);
    printf("cap_freq=%lu\n", (unsigned long)measured_capture_freq_hz);
    printf("gl_frames=%lu\n", (unsigned long)scandoubler_stat_frames);
    printf("gl_shorter=%lu\n", (unsigned long)scandoubler_stat_shorter);
    printf("gl_longer=%lu\n", (unsigned long)scandoubler_stat_longer);
    printf("gl_relocks=%lu\n", (unsigned long)scandoubler_stat_relocks);
    printf("gl_err_us=%ld\n", (long)scandoubler_stat_err_us);
    printf("gl_err_min_us=%ld\n", (long)scandoubler_stat_err_min_us);
    printf("gl_err_max_us=%ld\n", (long)scandoubler_stat_err_max_us);
    printf("gl_period_us=%lu\n", (unsigned long)scandoubler_stat_period_us);
    printf("gl_target_lines=%ld\n", (long)scandoubler_stat_target_lines);
    printf("gl_trim=%ld\n", (long)scandoubler_clock_trim);
}

// $frame output, sent in blocks
static uint8_t frame_out[1024];
static int frame_out_len;

// hash of each buffer line as it was last sent (the RGBI and the mono buffer have at most V_BUF_H lines)
static uint32_t frame_line_hash[V_BUF_H];

static void __not_in_flash_func(frame_put)(uint8_t byte)
{
    frame_out[frame_out_len++] = byte;

    if (frame_out_len == sizeof(frame_out))
    { // binary, so no CR is added before 0x0a bytes
        stdio_put_string((const char *)frame_out, frame_out_len, false, false);
        frame_out_len = 0;
    }
}

static void __not_in_flash_func(frame_put_literals)(const uint8_t *src, uint32_t count)
{
    if (count == 0)
        return;

    frame_put(count - 1);
    while (count--)
        frame_put(*src++);
}

// RLE: a control byte below 0x80 is followed by (c + 1) literal bytes, a control byte from 0x80 up by one byte
// that repeats (c - 0x80 + 3) times
static void __not_in_flash_func(frame_put_rle)(const uint8_t *src, uint32_t size)
{
    uint32_t lit_start = 0;
    uint32_t lit_count = 0;
    uint32_t i = 0;

    while (i < size)
    {
        uint32_t run = 1;

        while (i + run < size && run < 130 && src[i + run] == src[i])
            run++;

        if (run >= 3)
        {
            frame_put_literals(&src[lit_start], lit_count);
            lit_count = 0;
            frame_put(0x80 | (run - 3));
            frame_put(src[i]);
            i += run;
        }
        else
        {
            if (lit_count == 0)
                lit_start = i;

            i++;
            if (++lit_count == 128)
            {
                frame_put_literals(&src[lit_start], lit_count);
                lit_count = 0;
            }
        }
    }

    frame_put_literals(&src[lit_start], lit_count);
}

// After the header line come records until all lines are passed: a skip byte, then one changed line in RLE.
// Skip 0..254: that many unchanged lines, then the line (none once the skip reaches the last line);
// skip 255: 255 unchanged lines, no line follows.
static void __not_in_flash_func(print_serial_frame)(bool full)
{
    static uint8_t last_mode = 0xff;
    static uint16_t last_stride;
    static uint32_t last_frame;

    bool is_mono = (active_capture_mode == CAP_MODE_MONO);
    uint16_t width = is_mono ? MONO_BUF_W : rgbi_buf_w;
    uint16_t height = is_mono ? MONO_BUF_H : rgbi_buf_h;
    uint16_t stride = is_mono ? MONO_BUF_STRIDE : rgbi_buf_stride;

    // a hidden output stays hidden while the host asks for frames
    video_output_hidden_until = time_us_64() + 2000000;

    // the next captured frame, unless there is none (no signal)
    uint64_t wait_until = time_us_64() + 100000;
    while (frame_count == last_frame && time_us_64() < wait_until)
        tight_loop_contents();
    last_frame = frame_count;

    if (active_capture_mode != last_mode || stride != last_stride)
        full = true;
    last_mode = active_capture_mode;
    last_stride = stride;

    printf("$frame %d %u %u %u %lu\n", active_capture_mode, width, height, stride, (unsigned long)last_frame);

    const uint8_t *buf = (const uint8_t *)get_v_buf_preview();
    uint32_t skip = 0;

    frame_out_len = 0;
    for (uint16_t y = 0; y < height; y++)
    {
        const uint8_t *line = &buf[(uint32_t)y * stride];
        const uint32_t *words = (const uint32_t *)line; // the strides are multiples of 4
        uint32_t hash = 2166136261u; // FNV-1a over words

        for (uint16_t x = 0; x < stride / 4; x++)
            hash = (hash ^ words[x]) * 16777619u;

        if (!full && hash == frame_line_hash[y])
        {
            skip++;
            continue;
        }

        frame_line_hash[y] = hash;
        for (; skip >= 255; skip -= 255)
            frame_put(255);
        frame_put(skip);
        skip = 0;
        frame_put_rle(line, stride);
    }

    for (; skip >= 255; skip -= 255)
        frame_put(255);
    if (skip)
        frame_put(skip);

    if (frame_out_len)
        stdio_put_string((const char *)frame_out, frame_out_len, false, false);
}

static bool set_scandoubler_timing_value(const char *key, long value)
{
    settings_t sd = settings;

    if (value < 0 || value > 255)
        return false;

    if (strcmp(key, "sd_h_front_porch") == 0)
        sd.scandoubler_h_front_porch = value;
    else if (strcmp(key, "sd_h_sync") == 0)
        sd.scandoubler_h_sync_pulse = value;
    else if (strcmp(key, "sd_h_negative") == 0 && value <= 1)
        sd.scandoubler_sync_polarity = (sd.scandoubler_sync_polarity & ~0b01000000) | (value << 6);
    else if (strcmp(key, "sd_v_front_porch") == 0)
        sd.scandoubler_v_front_porch = value;
    else if (strcmp(key, "sd_v_sync") == 0)
        sd.scandoubler_v_sync_pulse = value;
    else if (strcmp(key, "sd_v_negative") == 0 && value <= 1)
        sd.scandoubler_sync_polarity = (sd.scandoubler_sync_polarity & ~0b10000000) | (value << 7);
    else if (strcmp(key, "sd_genlock_pos") == 0 && value <= SCANDOUBLER_GENLOCK_POS_MAX)
    { // read by the output every frame, no restart
        settings.scandoubler_genlock_pos = value;
        return true;
    }
    else
        return false;

    // same limits as the menu keys (horizontal values in steps of 2)
    if (sd.scandoubler_h_front_porch < SCANDOUBLER_H_FRONT_PORCH_MIN || sd.scandoubler_h_front_porch > SCANDOUBLER_H_FRONT_PORCH_MAX ||
        sd.scandoubler_h_sync_pulse < SCANDOUBLER_H_SYNC_PULSE_MIN || sd.scandoubler_h_sync_pulse > SCANDOUBLER_H_SYNC_PULSE_MAX ||
        sd.scandoubler_h_front_porch + sd.scandoubler_h_sync_pulse > SCANDOUBLER_H_PORCH_SYNC_MAX ||
        (sd.scandoubler_h_front_porch & 1) || (sd.scandoubler_h_sync_pulse & 1) ||
        sd.scandoubler_v_front_porch < SCANDOUBLER_V_FRONT_PORCH_MIN || sd.scandoubler_v_front_porch > SCANDOUBLER_V_FRONT_PORCH_MAX ||
        sd.scandoubler_v_sync_pulse < SCANDOUBLER_V_SYNC_PULSE_MIN || sd.scandoubler_v_sync_pulse > SCANDOUBLER_V_SYNC_PULSE_MAX ||
        sd.scandoubler_v_front_porch + sd.scandoubler_v_sync_pulse > SCANDOUBLER_V_PORCH_SYNC_MAX)
        return false;

    settings.scandoubler_h_front_porch = sd.scandoubler_h_front_porch;
    settings.scandoubler_h_sync_pulse = sd.scandoubler_h_sync_pulse;
    settings.scandoubler_v_front_porch = sd.scandoubler_v_front_porch;
    settings.scandoubler_v_sync_pulse = sd.scandoubler_v_sync_pulse;
    settings.scandoubler_sync_polarity = sd.scandoubler_sync_polarity;

    // restart the output so the new sync timing takes effect
    if (settings.scandoubler_mode)
    {
        stop_video_output();
        start_video_output(active_video_output);
    }

    return true;
}

static bool set_serial_command_value(const char *key, long value)
{
    bool is_mono = (active_capture_mode == CAP_MODE_MONO);
    bool is_vga = (settings.video_out_type == VGA);
    bool is_flag = (value == 0 || value == 1);
    int16_t x_max = is_mono ? shX_MONO_MAX : shX_MAX;
    int16_t y_max = is_mono ? shY_MONO_MAX : shY_MAX;

    if (strncmp(key, "sd_", 3) == 0)
        return set_scandoubler_timing_value(key, value);

    if (strcmp(key, "out_type") == 0 && value >= OUTPUT_TYPE_MIN && value <= OUTPUT_TYPE_MAX)
    { // same as the menu "o" keys: the new output starts in the default mode
        if (value != settings.video_out_type)
        {
            settings.video_out_type = value;
            settings.video_out_mode = VIDEO_OUT_MODE_DEF;

            if (active_video_output != settings.video_out_type)
            {
                stop_video_output();
                // Update the horizontal and vertical shift values for the new video mode
                settings.shX = video_modes[settings.video_out_mode]->shX;
                settings.shY = video_modes[settings.video_out_mode]->shY;
                start_video_output(settings.video_out_type);
            }
        }
    }
    else if (strcmp(key, "mode") == 0 && value >= VIDEO_OUT_MODE_MIN && value <= VIDEO_OUT_MODE_MAX &&
        (is_vga ? value != MODE_720x576_50Hz : value <= VIDEO_MODE_DVI_MAX))
    {
        if (value != settings.video_out_mode)
        {
            settings.video_out_mode = value;

            if (active_video_output == settings.video_out_type)
            {
                stop_video_output();
                // Update the horizontal and vertical shift values for the new video mode
                settings.shX = video_modes[settings.video_out_mode]->shX;
                settings.shY = video_modes[settings.video_out_mode]->shY;
                start_video_output(active_video_output);
            }
        }
    }
    else if (strcmp(key, "scanlines") == 0 && is_flag && is_vga)
    {
        settings.scanlines_mode = value;
        set_scanlines_mode();
    }
    else if (strcmp(key, "buffering") == 0 && is_flag)
    {
        settings.buffering_mode = value;
        set_buffering_mode(settings.buffering_mode);
    }
    else if (strcmp(key, "scandoubler") == 0 && is_flag)
        apply_scandoubler_mode(value);
    else if (strcmp(key, "frame_blend") == 0 && value >= FRAME_BLEND_MIN && value <= FRAME_BLEND_MAX)
    {
        settings.frame_blend = value;
        apply_frame_blend_mode(settings.frame_blend != FRAME_BLEND_OFF);
    }
    else if (strcmp(key, "sync_mode") == 0 && is_flag)
        set_video_sync_mode(value);
    else if (strcmp(key, "video_off") == 0 && is_flag)
    { // not saved: back on 2 s after the last $frame
        video_output_hidden_until = time_us_64() + 2000000;
        video_output_hidden = value;
    }
    else if (strcmp(key, "allow_512x192") == 0 && is_flag)
        settings.allow_512x192 = value;
    else if (strcmp(key, "pin_inv") == 0 && value >= 0 && value <= PIN_INVERSION_MASK)
        set_pin_inversion_mask(value);
    else if (strcmp(key, "delay") == 0 && value >= DELAY_MIN && value <= DELAY_MAX)
        set_capture_delay(value);
    else if (strcmp(key, "x_offset") == 0 && value >= 0 && value <= x_max)
        set_capture_shX(x_max - value);
    else if (strcmp(key, "y_offset") == 0 && value >= 0 && value <= y_max)
        set_capture_shY(value);
    else
        return false;

    return true;
}

static void handle_serial_command()
{
    char line[48];
    uint8_t len = 0;

    while (1)
    {
        int c = getchar_timeout_us(100000);

        if (c == PICO_ERROR_TIMEOUT || c == '\n' || c == '\r')
            break;

        if (len < sizeof(line) - 1)
            line[len++] = (char)c;
    }

    line[len] = 0;

    // split "<command> <key> <value>"
    char *key = strchr(line, ' ');
    char *value = NULL;

    if (key)
    {
        *key++ = 0;
        value = strchr(key, ' ');

        if (value)
            *value++ = 0;
    }

    bool ok = false;

    if (strcmp(line, "get") == 0)
    {
        print_serial_command_values();
        ok = true;
    }
    else if (strcmp(line, "set") == 0 && value)
    {
        char *end;
        long val = strtol(value, &end, 10);
        ok = (end != value) && set_serial_command_value(key, val);
    }
    else if (strcmp(line, "frame") == 0)
    {
        print_serial_frame(key && strcmp(key, "full") == 0);
        ok = true;
    }
    else if (strcmp(line, "save") == 0)
    {
        stop_video_output();
        save_settings(&settings);
        start_video_output(active_video_output);
        ok = true;
    }

    printf(ok ? "$ok\n" : "$err\n");
}

// Input helper function to consolidate repetitive input reading logic
char get_menu_input(int timeout_ms)
{
    int c = getchar_timeout_us(timeout_ms * 1000);

    if (c == '$')
    {
        handle_serial_command();
        return 0;
    }

    return (c == PICO_ERROR_TIMEOUT) ? 0 : (char)c;
}

void print_main_menu()
{
    printf("\n      * ZX RGB(I)/MONO to VGA/HDMI ");
    printf("%s", FW_VERSION);
    printf(" - ");
    printf("%s", HW_VERSION);
    printf(" *\n\n");

    printf("  o   set video output type (DVI/VGA)\n");
    printf("  v   set video resolution\n");

    if (settings.video_out_type == VGA)
        printf("  s   set scanlines mode\n");

    printf("  b   set buffering mode\n");
    printf("  l   toggle line scandoubler mode\n");
    printf("  g   set scandoubler sync timing\n");
    printf("  f   set frame blend mode (RGBI)\n");
    printf("  y   toggle video sync mode (composite/separate)\n");
    printf("  x   toggle allow 512x192 mono at 14 MHz\n");
    printf("  m   toggle pin inversion mask bit (0..6)\n");
    printf("  t   set capture delay and image position\n");

    printf("\n  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit configuration mode\n");
    printf("  w   save configuration\n");
    printf("  r   restart\n\n");
}

void print_video_out_menu()
{
    printf("\n      * Video resolution *\n\n");

    printf("  1    640x480 @60Hz (div 2)\n");

    switch (settings.video_out_type)
    {
    case DVI:
        printf("  2    720x576 @50Hz (div 2)\n");
        break;

    case VGA:
        printf("  2    800x600 @60Hz (div 2)\n");
        printf("  3   1024x768 @60Hz (div 3)\n");
        printf("  4   1024x768 @60Hz (div 4)\n");
        printf("  5  1280x1024 @60Hz (div 3)\n");
        printf("  6  1280x1024 @60Hz (div 4)\n");
        printf("  7    768x576 @60Hz (div 2)\n");
        break;

    default:
        break;
    }

    printf("\n  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_video_out_type_menu()
{
    printf("\n      * Video output type *\n\n");

    printf("  1   DVI\n");
    printf("  2   VGA\n\n");

    printf("  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_scanlines_mode_menu()
{
    printf("\n      * Scanlines mode *\n\n");

    printf("  s   change scanlines mode\n\n");

    printf("  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_buffering_mode_menu()
{
    printf("\n      * Buffering mode *\n\n");

    printf("  b   change buffering mode\n\n");

    printf("  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_image_tuning_menu()
{
    printf("\n      * Capture delay and image position *\n\n");

    printf("  a   increment delay (+1)\n");
    printf("  z   decrement delay (-1)\n\n");

    printf("  i   shift image UP\n");
    printf("  k   shift image DOWN\n");
    printf("  j   shift image LEFT\n");
    printf("  l   shift image RIGHT\n\n");

    printf("  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_scandoubler_timing_menu()
{
    printf("\n      * Scandoubler sync timing *\n\n");

    printf("  j   shift image LEFT  (H front porch +2)\n");
    printf("  l   shift image RIGHT (H front porch -2)\n");
    printf("  i   shift image UP    (V front porch +1)\n");
    printf("  k   shift image DOWN  (V front porch -1)\n\n");

    printf("  a   increment H sync width (+2)\n");
    printf("  z   decrement H sync width (-2)\n");
    printf("  s   increment V sync width (+1)\n");
    printf("  x   decrement V sync width (-1)\n\n");

    printf("  n   toggle H sync polarity\n");
    printf("  m   toggle V sync polarity\n");
    printf("  f   change genlock mode\n");
    printf("  d   reset to defaults\n");
    printf("  c   show genlock statistics\n\n");

    printf("  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_test_menu()
{
    printf("\n      * Tests *\n\n");

    printf("  1   draw welcome image (vertical stripes)\n");
    printf("  2   draw welcome image (horizontal stripes)\n");
    printf("  3   draw \"NO SIGNAL\" screen\n");
    printf("  i   show captured frame count\n");

    printf("\n  p   show configuration\n");
    printf("  h   show help (this menu)\n");
    printf("  q   exit to main menu\n\n");
}

void print_video_out_type()
{
    printf("  Video output type ........... ");

    switch (settings.video_out_type)
    {
    case DVI:
        printf("DVI\n");
        break;

    case VGA:
        printf("VGA\n");
        break;

    default:
        break;
    }
}

void print_video_out_mode()
{
    printf("  Video resolution ............ ");

    switch (settings.video_out_mode)
    {
    case MODE_640x480_60Hz:
        printf("640x480 @60Hz\n");
        break;

    case MODE_720x576_50Hz:
        printf("720x576 @50Hz\n");
        break;

    case MODE_800x600_60Hz:
        printf("800x600 @60Hz\n");
        break;

    case MODE_1024x768_60Hz_d3:
        printf("1024x768 @60Hz (div 3)\n");
        break;

    case MODE_1024x768_60Hz_d4:
        printf("1024x768 @60Hz (div 4)\n");
        break;

    case MODE_1280x1024_60Hz_d3:
        printf("1280x1024 @60Hz (div 3)\n");
        break;

    case MODE_1280x1024_60Hz_d4:
        printf("1280x1024 @60Hz (div 4)\n");
        break;

    case MODE_768x576_60Hz:
        printf("768x576 @60Hz\n");
        break;

    default:
        break;
    }
}

void print_scanlines_mode()
{
    printf("  Scanlines ................... ");

    if (settings.scanlines_mode)
        printf("enabled\n");
    else
        printf("disabled\n");
}

void print_buffering_mode()
{
    printf("  Buffering mode .............. ");

    if (settings.buffering_mode)
        printf("x3\n");
    else
        printf("x1\n");
}

void print_frame_blend_mode()
{
    printf("  Frame blend (RGBI) .......... ");
    static const char *frame_blend_names[] = {"disabled", "mix", "mix 3:1 (VGA)", "lines (scandoubler)", "lines 3:1 (scandoubler)", "dots (scandoubler)", "dots 3:1 (scandoubler)", "phase pattern (scandoubler)"};
    printf("%s\n", frame_blend_names[settings.frame_blend]);
}

void print_scandoubler_mode()
{
    printf("  Line scandoubler ............ ");
    printf("%s\n", settings.scandoubler_mode ? "enabled" : "disabled");
}

void print_video_sync_mode()
{
    printf("  Video sync mode ............. ");
    printf("%s\n", settings.video_sync_mode ? "separate" : "composite");
}

void print_allow_512x192_mode()
{
    printf("  Allow 512x192 (14M mono) .... ");
    printf("%s\n", settings.allow_512x192 ? "enabled" : "disabled");
}

void print_pin_inversion_mask()
{
    printf("  Pin inversion mask .......... 0x%02X\n", settings.pin_inversion_mask);
}

void print_input_capture_mode()
{
    printf("  Input mode (auto) ........... ");
    if (active_capture_mode == CAP_MODE_MONO)
        printf("14 MHz 728x304 Mono 1-bit (x3)\n");
    else if (active_capture_mode == CAP_MODE_RGBI_3_5M)
        printf("3.5 MHz ZX RGBI 4-bit (DDR 7M)\n");
    else if (active_capture_mode == CAP_MODE_RGBI_14M_DIV2)
        printf("14 MHz / 2 ZX RGBI 4-bit (x3)\n");
    else
        printf("7 MHz ZX RGBI 4-bit (x3)\n");
    printf("  Measured pixel clock ........ %lu Hz\n", (unsigned long)measured_capture_freq_hz);
}

void print_capture_delay()
{
    printf("  Capture delay ............... ");
    printf("%d\n", active_capture_mode == CAP_MODE_MONO ? settings.delay_mono : settings.delay);
}

void print_x_offset()
{
    printf("  X offset .................... ");
    if (active_capture_mode == CAP_MODE_MONO)
        printf("%d\n", shX_MONO_MAX - settings.shX_mono);
    else
        printf("%d\n", shX_MAX - settings.shX);
}

void print_y_offset()
{
    printf("  Y offset .................... ");
    printf("%d\n", active_capture_mode == CAP_MODE_MONO ? settings.shY_mono : settings.shY);
}

void print_scandoubler_timing()
{
    printf("  Scandoubler H front porch ... %d\n", settings.scandoubler_h_front_porch);
    printf("  Scandoubler H sync .......... %d (%s)\n", settings.scandoubler_h_sync_pulse, (settings.scandoubler_sync_polarity & 0b01000000) ? "negative" : "positive");
    printf("  Scandoubler V front porch ... %d\n", settings.scandoubler_v_front_porch);
    printf("  Scandoubler V sync .......... %d (%s)\n", settings.scandoubler_v_sync_pulse, (settings.scandoubler_sync_polarity & 0b10000000) ? "negative" : "positive");

    // genlock by the pixel clock (the line length on DVI), where its frame length changes go, or none (genlock_pos_t order)
    static const char *genlock_pos_names[] = {"pixel clock", "V front porch lines", "V sync lines", "last active line", "off (frame repeat or skip)"};
    bool line_length = (settings.scandoubler_genlock_pos == GENLOCK_CLOCK && active_video_output == DVI);
    printf("  Scandoubler genlock ......... %s\n", line_length ? "line length" : genlock_pos_names[settings.scandoubler_genlock_pos]);
}

void print_scandoubler_stats()
{
    // phase error in output pixels: 27 px per us; one frame length step = one 864-pixel line
    // drift > 0: output frame is longer than the input frame (corrected by shorter frames)
    // without genlock the steps are whole frames: skipped (shorter) and repeated (longer) ones
    bool genlock_off = (settings.scandoubler_genlock_pos == GENLOCK_OFF);
    uint32_t frames = scandoubler_stat_frames;
    int32_t steps = (int32_t)scandoubler_stat_shorter - (int32_t)scandoubler_stat_longer;

    if (genlock_off)
        steps *= scandoubler_stat_target_lines;

    printf("  Genlock frames .............. %lu\n", (unsigned long)frames);
    printf(genlock_off ? "  Skipped / repeated frames ... %lu / %lu\n" : "  Shorter / longer frames ..... %lu / %lu\n",
           (unsigned long)scandoubler_stat_shorter, (unsigned long)scandoubler_stat_longer);
    printf("  Relocks ..................... %lu\n", (unsigned long)scandoubler_stat_relocks);
    printf("  Phase error ................. %ld px (%ld us)\n", (long)scandoubler_stat_err_us * 27, (long)scandoubler_stat_err_us);
    printf("  Phase error min / max ....... %ld / %ld px\n", (long)scandoubler_stat_err_min_us * 27, (long)scandoubler_stat_err_max_us * 27);

    // input frame in output lines (32 us each): the fraction is the per-frame drift taken by line steps
    uint32_t period_us = scandoubler_stat_period_us;
    printf("  Input frame ................. %lu us (%lu.%02lu lines)\n", (unsigned long)period_us, (unsigned long)(period_us / 32), (unsigned long)((period_us % 32) * 100 / 32));
    printf("  Nominal frame ............... %ld lines\n", (long)scandoubler_stat_target_lines);
    if (active_video_output == DVI)
        printf("  Line length trim ............ %+ld lines of 4 px a frame\n", (long)scandoubler_clock_trim);
    else
        printf("  Pixel clock trim ............ %+ld/256\n", (long)scandoubler_clock_trim);

    if (frames)
        printf("  Drift per 100 frames ........ %ld px\n", (long)((int64_t)steps * 86400 / frames));
}

void print_dividers()
{
    uint16_t div_int;
    uint8_t div_frac;

    video_mode_t video_mode = *(video_modes[settings.video_out_mode]);

    printf("\n  System clock frequency ...... ");
    printf("%d", clock_get_hz(clk_sys));
    printf(" Hz\n");

    if (settings.video_out_type == VGA)
    {
        uint8_t h_div = (active_capture_mode == CAP_MODE_MONO) ? ((video_mode.h_visible_area >= 1024) ? 2 : 1) : video_mode.div;
        printf("  Video output clock divider .. ");

        pio_calculate_clkdiv_from_float(((float)clock_get_hz(clk_sys) * h_div) / video_mode.pixel_freq, &div_int, &div_frac);

        printf("%.8f", (div_int + (float)div_frac / 256));

        printf(" ( ");
        printf("0x");
        print_byte_hex((uint8_t)(div_int >> 8));
        print_byte_hex((uint8_t)(div_int & 0xff));
        print_byte_hex(div_frac);
        printf(" )\n");
    }

    printf("\n");
}

void print_settings()
{
    printf("\n");
    print_video_out_type();
    print_video_out_mode();

    if (settings.video_out_type == VGA)
        print_scanlines_mode();

    print_buffering_mode();
    print_scandoubler_mode();
    print_frame_blend_mode();
    print_video_sync_mode();
    print_allow_512x192_mode();
    print_pin_inversion_mask();
    print_input_capture_mode();
    print_capture_delay();
    print_x_offset();
    print_y_offset();
    print_dividers();
    printf("\n");
}

void handle_serial_menu()
{
    char inchar = get_menu_input(100);

    if (inchar == 0)
        return;

    inchar = 'h';

    printf(" Entering the configuration mode\n\n");

    while (1)
    {
        if (inchar != 'h')
            inchar = get_menu_input(10); // 10ms timeout

        switch (inchar)
        {
        case 'p':
            print_settings();
            inchar = 0;
            break;

        case 'o':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                uint8_t video_out_type = settings.video_out_type;

                switch (inchar)
                {
                case 'p':
                    print_video_out_type();
                    break;

                case 'h':
                    print_video_out_type_menu();
                    break;

                case '1':
                    settings.video_out_type = DVI;
                    settings.video_out_mode = VIDEO_OUT_MODE_DEF;
                    print_video_out_type();
                    break;

                case '2':
                    settings.video_out_type = VGA;
                    settings.video_out_mode = VIDEO_OUT_MODE_DEF;
                    print_video_out_type();
                    break;

                default:
                    break;
                }

                if (video_out_type != settings.video_out_type && active_video_output != settings.video_out_type)
                {
                    stop_video_output();
                    // Update the horizontal and vertical shift values for the new video mode
                    settings.shX = video_modes[settings.video_out_mode]->shX;
                    settings.shY = video_modes[settings.video_out_mode]->shY;
                    start_video_output(settings.video_out_type);
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'v':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                uint8_t video_out_mode = settings.video_out_mode;

                switch (inchar)
                {
                case 'p':
                    print_video_out_mode();
                    break;

                case 'h':
                    print_video_out_menu();
                    break;

                case '1':
                    settings.video_out_mode = MODE_640x480_60Hz;
                    print_video_out_mode();
                    break;

                case '2':
                    if (settings.video_out_type == DVI)
                        settings.video_out_mode = MODE_720x576_50Hz;
                    else
                        settings.video_out_mode = MODE_800x600_60Hz;

                    print_video_out_mode();
                    break;

                case '3':
                    if (settings.video_out_type == VGA)
                    {
                        settings.video_out_mode = MODE_1024x768_60Hz_d3;
                        print_video_out_mode();
                    }

                    break;

                case '4':
                    if (settings.video_out_type == VGA)
                    {
                        settings.video_out_mode = MODE_1024x768_60Hz_d4;
                        print_video_out_mode();
                    }

                    break;

                case '5':
                    if (settings.video_out_type == VGA)
                    {
                        settings.video_out_mode = MODE_1280x1024_60Hz_d3;
                        print_video_out_mode();
                    }

                    break;

                case '6':
                    if (settings.video_out_type == VGA)
                    {
                        settings.video_out_mode = MODE_1280x1024_60Hz_d4;
                        print_video_out_mode();
                    }

                    break;

                case '7':
                    if (settings.video_out_type == VGA)
                    {
                        settings.video_out_mode = MODE_768x576_60Hz;
                        print_video_out_mode();
                    }

                    break;

                default:
                    break;
                }

                if (video_out_mode != settings.video_out_mode && active_video_output == settings.video_out_type)
                {
                    stop_video_output();
                    // Update the horizontal and vertical shift values for the new video mode
                    settings.shX = video_modes[settings.video_out_mode]->shX;
                    settings.shY = video_modes[settings.video_out_mode]->shY;
                    start_video_output(active_video_output);
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 's':
        {
            if (settings.video_out_type != VGA)
            {
                inchar = 0;
                break;
            }

            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                switch (inchar)
                {
                case 'p':
                    print_scanlines_mode();
                    break;

                case 'h':
                    print_scanlines_mode_menu();
                    break;

                case 's':
                    settings.scanlines_mode = !settings.scanlines_mode;
                    print_scanlines_mode();
                    set_scanlines_mode();
                    break;

                default:
                    break;
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'b':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                switch (inchar)
                {
                case 'p':
                    print_buffering_mode();
                    break;

                case 'h':
                    print_buffering_mode_menu();
                    break;

                case 'b':
                    settings.buffering_mode = !settings.buffering_mode;
                    print_buffering_mode();
                    set_buffering_mode(settings.buffering_mode);
                    break;

                default:
                    break;
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'l':
            apply_scandoubler_mode(!settings.scandoubler_mode);
            print_scandoubler_mode();
            inchar = 0;
            break;

        case 'f':
            settings.frame_blend = next_frame_blend_mode(settings.frame_blend);
            print_frame_blend_mode();
            apply_frame_blend_mode(settings.frame_blend != FRAME_BLEND_OFF);
            inchar = 0;
            break;

        case 'y':
            set_video_sync_mode(!settings.video_sync_mode);
            print_video_sync_mode();
            inchar = 0;
            break;

        case 'x':
            settings.allow_512x192 = !settings.allow_512x192;
            print_allow_512x192_mode();
            inchar = 0;
            break;

        case 'm':
            printf("  Toggle bit (0=B,1=G,2=R,3=I,4=HS,5=VS,6=F): ");
            {
                char bit_ch = get_menu_input(5000);
                if (bit_ch >= '0' && bit_ch <= '6')
                    set_pin_inversion_mask(settings.pin_inversion_mask ^ (uint8_t)(1u << (bit_ch - '0')));
                printf("\n");
                print_pin_inversion_mask();
            }
            inchar = 0;
            break;

        case 't':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                bool is_mono = (active_capture_mode == CAP_MODE_MONO);

                switch (inchar)
                {

                case 'p':
                    print_capture_delay();
                    print_x_offset();
                    print_y_offset();
                    break;

                case 'h':
                    print_image_tuning_menu();
                    break;

                case 'a':
                    set_capture_delay((is_mono ? settings.delay_mono : settings.delay) + 1);
                    print_capture_delay();
                    break;

                case 'z':
                    set_capture_delay((is_mono ? settings.delay_mono : settings.delay) - 1);
                    print_capture_delay();
                    break;

                case 'j':
                    set_capture_shX((is_mono ? settings.shX_mono : settings.shX) + 1);
                    print_x_offset();
                    break;

                case 'l':
                    set_capture_shX((is_mono ? settings.shX_mono : settings.shX) - 1);
                    print_x_offset();
                    break;

                case 'i':
                    set_capture_shY((is_mono ? settings.shY_mono : settings.shY) + 1);
                    print_y_offset();
                    break;

                case 'k':
                    set_capture_shY((is_mono ? settings.shY_mono : settings.shY) - 1);
                    print_y_offset();
                    break;

                default:
                    break;
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'g':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                uint8_t h_front_porch = settings.scandoubler_h_front_porch;
                uint8_t h_sync_pulse = settings.scandoubler_h_sync_pulse;
                uint8_t v_front_porch = settings.scandoubler_v_front_porch;
                uint8_t v_sync_pulse = settings.scandoubler_v_sync_pulse;
                uint8_t sync_polarity = settings.scandoubler_sync_polarity;
                genlock_pos_t genlock_pos = settings.scandoubler_genlock_pos;

                switch (inchar)
                {
                case 'p':
                    print_scandoubler_timing();
                    break;

                case 'c':
                    print_scandoubler_stats();
                    break;

                case 'h':
                    print_scandoubler_timing_menu();
                    break;

                case 'j':
                    if (h_front_porch + 2 <= SCANDOUBLER_H_FRONT_PORCH_MAX && h_front_porch + 2 + h_sync_pulse <= SCANDOUBLER_H_PORCH_SYNC_MAX)
                        settings.scandoubler_h_front_porch += 2;
                    break;

                case 'l':
                    if (h_front_porch - 2 >= SCANDOUBLER_H_FRONT_PORCH_MIN)
                        settings.scandoubler_h_front_porch -= 2;
                    break;

                case 'i':
                    if (v_front_porch + 1 <= SCANDOUBLER_V_FRONT_PORCH_MAX && v_front_porch + 1 + v_sync_pulse <= SCANDOUBLER_V_PORCH_SYNC_MAX)
                        settings.scandoubler_v_front_porch++;
                    break;

                case 'k':
                    if (v_front_porch - 1 >= SCANDOUBLER_V_FRONT_PORCH_MIN)
                        settings.scandoubler_v_front_porch--;
                    break;

                case 'a':
                    if (h_sync_pulse + 2 <= SCANDOUBLER_H_SYNC_PULSE_MAX && h_front_porch + h_sync_pulse + 2 <= SCANDOUBLER_H_PORCH_SYNC_MAX)
                        settings.scandoubler_h_sync_pulse += 2;
                    break;

                case 'z':
                    if (h_sync_pulse - 2 >= SCANDOUBLER_H_SYNC_PULSE_MIN)
                        settings.scandoubler_h_sync_pulse -= 2;
                    break;

                case 's':
                    if (v_sync_pulse + 1 <= SCANDOUBLER_V_SYNC_PULSE_MAX && v_front_porch + v_sync_pulse + 1 <= SCANDOUBLER_V_PORCH_SYNC_MAX)
                        settings.scandoubler_v_sync_pulse++;
                    break;

                case 'x':
                    if (v_sync_pulse - 1 >= SCANDOUBLER_V_SYNC_PULSE_MIN)
                        settings.scandoubler_v_sync_pulse--;
                    break;

                case 'n':
                    settings.scandoubler_sync_polarity ^= 0b01000000; // H sync polarity bit
                    break;

                case 'm':
                    settings.scandoubler_sync_polarity ^= 0b10000000; // V sync polarity bit
                    break;

                case 'f':
                    settings.scandoubler_genlock_pos = (genlock_pos >= SCANDOUBLER_GENLOCK_POS_MAX) ? SCANDOUBLER_GENLOCK_POS_MIN : genlock_pos + 1;
                    break;

                case 'd':
                    settings.scandoubler_h_front_porch = SCANDOUBLER_H_FRONT_PORCH_DEF;
                    settings.scandoubler_h_sync_pulse = SCANDOUBLER_H_SYNC_PULSE_DEF;
                    settings.scandoubler_v_front_porch = SCANDOUBLER_V_FRONT_PORCH_DEF;
                    settings.scandoubler_v_sync_pulse = SCANDOUBLER_V_SYNC_PULSE_DEF;
                    settings.scandoubler_sync_polarity = SCANDOUBLER_SYNC_POLARITY_DEF;
                    settings.scandoubler_genlock_pos = SCANDOUBLER_GENLOCK_POS_DEF;
                    break;

                default:
                    break;
                }

                if (h_front_porch != settings.scandoubler_h_front_porch ||
                    h_sync_pulse != settings.scandoubler_h_sync_pulse ||
                    v_front_porch != settings.scandoubler_v_front_porch ||
                    v_sync_pulse != settings.scandoubler_v_sync_pulse ||
                    sync_polarity != settings.scandoubler_sync_polarity ||
                    genlock_pos != settings.scandoubler_genlock_pos)
                {
                    // restart the output so the new sync timing takes effect
                    if (settings.scandoubler_mode)
                    {
                        stop_video_output();
                        start_video_output(active_video_output);
                    }

                    print_scandoubler_timing();
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'T':
        {
            inchar = 'h';

            while (1)
            {
                if (inchar != 'h')
                    inchar = get_menu_input(10);

                switch (inchar)
                {
                case 'p':
                    print_settings();
                    break;

                case 'h':
                    print_test_menu();
                    break;

                case '1':
                case '2':
                case '3':
                {
                    uint32_t frame_count_tmp = frame_count;

                    sleep_ms(100);

                    if (frame_count == frame_count_tmp) // draw the screen only if capture is not active
                    {
                        printf("  Drawing the screen...\n");

                        if (inchar == '1')
                            draw_welcome_screen(*(video_modes[settings.video_out_mode]));
                        else if (inchar == '2')
                            draw_welcome_screen_h(*(video_modes[settings.video_out_mode]));
                        else
                            draw_no_signal(*(video_modes[settings.video_out_mode]));
                    }

                    break;
                }

                case 'i':
                    printf("  Current frame count ......... ");
                    printf("%d\n", frame_count);
                    break;

                default:
                    break;
                }

                if (inchar == 'q')
                {
                    inchar = 'h';
                    break;
                }

                inchar = 0;
            }

            break;
        }

        case 'h':
            print_main_menu();
            inchar = 0;
            break;

        case 'w':
            printf("  Saving settings...\n");
            stop_video_output();
            save_settings(&settings);
            start_video_output(active_video_output);
            inchar = 0;
            break;

        case 'r':
            printf("  Restarting........\n");
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);
            break;

        default:
            break;
        }

        if (inchar == 'q')
        {
            inchar = 0;
            printf(" Leaving the configuration mode\n\n");
            break;
        }
    }
}

#endif
