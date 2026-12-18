/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "pico/stdio.h"

#include "g_config.h"
#include "serial_menu.h"
#include "options.h"
#include "rgb_capture.h"
#include "settings.h"
#include "v_buf.h"
#include "video_output.h"
#include "vga.h"

#ifdef SERIAL_MENU_ENABLE // Compile serial menu code only if enabled in the configuration

// External variables that need to be accessed
extern settings_t settings;
extern video_out_type_t active_video_output;

// Protocol for host tools (the Web Serial page), one line per command, ended with '\n':
//   $get                 settings and status as key=value lines, and what the host needs to show them:
//                          <key>.opts=<value>=<name>|...   the choices of a list setting that can be chosen now
//                          <key>.range=<min>,<max>,<step>  the limits of a numeric setting
//                          off=<key>,...                   settings that have no effect now
//                          stat.<name>=<text>              scandoubler genlock statistics, ready to show
//   $set <key> <value>   change a setting (video_off 1: black output for a faster $frame, not saved, back on
//                        2 s after the last $frame)
//   $save                save settings to flash
//   $frame [full]        the next captured picture: a "$frame <cap_mode> <width> <height> <stride> <frame_count>"
//                        line, then the lines changed since the last $frame (all of them with "full"),
//                        see print_serial_frame; RGBI 2 pixels a byte (low nibble first, bits IRGB), mono 8 (MSB first)
// The reply ends with a "$ok" or "$err" line.

// the choices of a list setting that can be chosen now
static void print_serial_options(const char *key, options_t list)
{
    const char *separator = "";

    printf("%s.opts=", key);

    for (uint8_t i = 0; i < option_count(list); i++)
    {
        uint8_t value = option_at(list, i);

        if (option_available(list, value))
        {
            printf("%s%d=%s", separator, value, option_name(list, value));
            separator = "|";
        }
    }

    printf("\n");
}

// scandoubler genlock statistics as "stat.<name>=<text>" lines
static void print_serial_stats()
{
    // phase error in output pixels: 27 px per us; one frame length step = one 864-pixel line
    // drift > 0: output frame is longer than the input frame (corrected by shorter frames)
    // without genlock the steps are whole frames: skipped (shorter) and repeated (longer) ones
    bool genlock_off = (settings.scandoubler_genlock_pos == GENLOCK_OFF);
    uint32_t frames = scandoubler_stat_frames;
    uint32_t period_us = scandoubler_stat_period_us;
    int32_t steps = (int32_t)scandoubler_stat_shorter - (int32_t)scandoubler_stat_longer;

    if (genlock_off)
        steps *= scandoubler_stat_target_lines;

    printf("stat.Frames=%lu\n", (unsigned long)frames);
    printf("stat.%s=%lu / %lu\n", genlock_off ? "Skipped / repeated frames" : "Shorter / longer frames",
           (unsigned long)scandoubler_stat_shorter, (unsigned long)scandoubler_stat_longer);
    printf("stat.Relocks=%lu\n", (unsigned long)scandoubler_stat_relocks);
    printf("stat.Phase error=%ld px (%ld us)\n", (long)scandoubler_stat_err_us * 27, (long)scandoubler_stat_err_us);
    printf("stat.Phase error min / max=%ld / %ld px\n", (long)scandoubler_stat_err_min_us * 27, (long)scandoubler_stat_err_max_us * 27);
    // input frame in output lines (32 us each): the fraction is the per-frame drift
    printf("stat.Input frame=%lu us (%lu.%02lu lines)\n", (unsigned long)period_us, (unsigned long)(period_us / 32), (unsigned long)((period_us % 32) * 100 / 32));
    printf("stat.Nominal frame=%ld lines\n", (long)scandoubler_stat_target_lines);

    if (!genlock_off && active_video_output == DVI)
        printf("stat.Line length trim=%+ld lines of 4 px a frame\n", (long)scandoubler_clock_trim);
    else if (!genlock_off)
        printf("stat.Pixel clock trim=%+ld/256\n", (long)scandoubler_clock_trim);

    if (frames)
        printf("stat.Drift per 100 frames=%ld px\n", (long)((int64_t)steps * 86400 / frames));
}

static void print_serial_command_values()
{
    bool is_mono = (active_capture_mode == CAP_MODE_MONO);

    printf("fw=%s\n", FW_VERSION);
    printf("out_type=%d\n", settings.video_out_type);
    printf("mode=%d\n", settings.video_out_mode);
    printf("scanlines=%d\n", settings.scanlines_mode ? 1 : 0);
    printf("buffering=%d\n", settings.buffering_mode ? 1 : 0);
    printf("scandoubler=%d\n", settings.scandoubler_mode ? 1 : 0);
    printf("frame_blend=%d\n", frame_blend_shown(settings.frame_blend));
    printf("sync_mode=%d\n", settings.video_sync_mode ? 1 : 0);
    printf("allow_512x192=%d\n", settings.allow_512x192 ? 1 : 0);
    printf("pin_inv=%d\n", settings.pin_inversion_mask);
    printf("delay=%d\n", is_mono ? settings.delay_mono : settings.delay);
    printf("x_offset=%d\n", is_mono ? shX_MONO_MAX - settings.shX_mono : shX_MAX - settings.shX);
    printf("y_offset=%d\n", is_mono ? settings.shY_mono : settings.shY);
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

    print_serial_options("out_type", OPTIONS_OUT_TYPE);
    print_serial_options("mode", OPTIONS_MODE);
    print_serial_options("frame_blend", OPTIONS_FRAME_BLEND);
    print_serial_options("sync_mode", OPTIONS_SYNC_MODE);
    print_serial_options("sd_genlock_pos", OPTIONS_GENLOCK);
    print_serial_options("cap_mode", OPTIONS_CAP_MODE);

    printf("delay.range=%d,%d,1\n", DELAY_MIN, DELAY_MAX);
    printf("x_offset.range=0,%d,1\n", is_mono ? shX_MONO_MAX : shX_MAX);
    printf("y_offset.range=0,%d,1\n", is_mono ? shY_MONO_MAX : shY_MAX);
    printf("sd_h_front_porch.range=%d,%d,2\n", SCANDOUBLER_H_FRONT_PORCH_MIN, SCANDOUBLER_H_FRONT_PORCH_MAX);
    printf("sd_h_sync.range=%d,%d,2\n", SCANDOUBLER_H_SYNC_PULSE_MIN, SCANDOUBLER_H_SYNC_PULSE_MAX);
    printf("sd_v_front_porch.range=%d,%d,1\n", SCANDOUBLER_V_FRONT_PORCH_MIN, SCANDOUBLER_V_FRONT_PORCH_MAX);
    printf("sd_v_sync.range=%d,%d,1\n", SCANDOUBLER_V_SYNC_PULSE_MIN, SCANDOUBLER_V_SYNC_PULSE_MAX);

    printf("off=%s%s%s%s%s\n", setting_unused(SETTING_MODE) ? "mode," : "", setting_unused(SETTING_SCANLINES) ? "scanlines," : "",
           setting_unused(SETTING_BUFFERING) ? "buffering," : "", setting_unused(SETTING_FRAME_BLEND) ? "frame_blend," : "",
           setting_unused(SETTING_SCANDOUBLER_TIMING) ? "sd_h_front_porch,sd_h_sync,sd_h_negative,sd_v_front_porch,sd_v_sync,sd_v_negative,sd_genlock_pos," : "");

    if (settings.scandoubler_mode)
        print_serial_stats();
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
    { // read by the output every frame, no restart; the statistics start anew for the new mode
        if (settings.scandoubler_genlock_pos != value)
        {
            settings.scandoubler_genlock_pos = value;
            scandoubler_stat_reset();
        }
        return true;
    }
    else
        return false;

    // horizontal values in steps of 2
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
    { // the new output starts in the default mode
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
    else if (strcmp(key, "mode") == 0 && value >= VIDEO_OUT_MODE_MIN && value <= VIDEO_OUT_MODE_MAX && option_available(OPTIONS_MODE, value))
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

// Called from the main loop: takes a command if one has come. There is no text menu any more, so other input
// gets a hint.
void handle_serial_menu()
{
    int c = getchar_timeout_us(100000);

    if (c == '$')
    {
        handle_serial_command();
        return;
    }

    if (c == PICO_ERROR_TIMEOUT || c <= ' ')
        return;

    // the rest of the line
    while (c != PICO_ERROR_TIMEOUT && c != '\n' && c != '\r')
        c = getchar_timeout_us(20000);

    printf("Commands: $get, $set <key> <value>, $save, $frame [full]. Settings page: web/distr/zx-rgbi-config.html\n");
}

#endif
