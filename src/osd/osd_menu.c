/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "hardware/timer.h"

#include "g_config.h"
#include "osd_menu.h"
#include "font.h"
#include "osd.h"
#include "rgb_capture.h"
#include "settings.h"
#include "video_output.h"

// Pin inversion mask bit positions for menu items
static const uint8_t mask_bit_positions[] = {
    CAP_F,
    CAP_HS,
    CAP_VS,
    CAP_I,
    CAP_R,
    CAP_G,
    CAP_B,
};

// Main menu item indices
#define MAIN_ITEM_OUTPUT 0
#define MAIN_ITEM_CAPTURE 1
#define MAIN_ITEM_IMAGE_ADJ 2
#define MAIN_ITEM_ABOUT 3
#define MAIN_ITEM_SAVE 4
#define MAIN_ITEM_EXIT 5
#define MAIN_ITEM_COUNT 6

extern settings_t settings;
extern video_out_type_t active_video_output;
extern volatile bool restart_capture;

osd_menu_state_t osd_menu_state = {
    .selected_item = 0,
    .tuning_mode = false};

osd_menu_nav_t osd_menu = {0};
static bool osd_banner_active = false;
static uint64_t osd_banner_start_us = 0;

static void osd_menu_hide(void)
{
    // Hide menu and block button input until all buttons are released.
    osd_hide();
    osd_state.menu_active = false;
    osd_block_buttons_until_release();
}

// Navigate back to the parent menu, restoring the previous selection.
// Returns true if navigation occurred (sets menu_changed in callers).
static bool osd_menu_go_back(void)
{
    if (osd_menu.menu_depth == 0)
        return false;

    osd_menu.menu_depth--;
    osd_menu.current_menu = osd_menu.menu_stack[osd_menu.menu_depth];
    osd_menu_state.selected_item = osd_menu.item_stack[osd_menu.menu_depth];
    osd_menu_state.tuning_mode = false;
    osd_state.needs_redraw = true;
    return true;
}

// Enter a child submenu, saving current position on the stack.
// Returns true (always sets menu_changed in callers).
static bool osd_menu_enter_submenu(uint8_t menu_type)
{
    if (osd_menu.menu_depth >= 4)
        return false;

    osd_menu.menu_stack[osd_menu.menu_depth] = osd_menu.current_menu;
    osd_menu.item_stack[osd_menu.menu_depth] = osd_menu_state.selected_item;
    osd_menu.menu_depth++;
    osd_menu.current_menu = menu_type;
    osd_menu_state.selected_item = 0;
    osd_menu_state.tuning_mode = false;
    osd_state.needs_redraw = true;
    return true;
}

// Flush pending render operations.
static void osd_flush_render(void)
{
    if (osd_state.needs_redraw)
    {
        osd_update_text_buffer();
        osd_state.needs_redraw = false;
        osd_state.text_updated = true;
    }

    if (osd_state.text_updated)
    {
        osd_render_text_to_buffer();
        osd_state.text_updated = false;
    }
}

void osd_menu_init()
{
    memset(&osd_menu_state, 0, sizeof(osd_menu_state));
    memset(&osd_menu, 0, sizeof(osd_menu));
    osd_menu.current_menu = MENU_TYPE_MAIN;
    osd_banner_active = false;
}

void osd_show_status_banner(const char *msg)
{
    if (!osd_state.enabled || osd_state.menu_active || !msg)
        return;

    osd_font = osd_font_style_1;
    osd_mode.x = 0;
    osd_mode.y = 2; // Bottom
    osd_mode.columns = 26;
    osd_mode.rows = 3;
    osd_mode.border_enabled = true;
    osd_mode.full_width = false;
    osd_mode.width = osd_mode.columns * OSD_FONT_WIDTH;
    osd_mode.height = osd_mode.rows * OSD_FONT_HEIGHT;
    osd_mode.buffer_size = osd_mode.width * osd_mode.height / 2;

    osd_set_position();
    osd_clear_text_buffer();
    osd_show();
    osd_text_print_centered(1, msg, OSD_COLOR_TEXT, OSD_COLOR_BACKGROUND, 0);
    osd_render_text_to_buffer();
    osd_state.needs_redraw = false;
    osd_state.text_updated = false;

    osd_banner_active = true;
    osd_banner_start_us = time_us_64();
}

void osd_menu_update()
{
    if (!osd_state.enabled)
        return;

    // If menu is not active, check banner timeout and activation buttons
    if (!osd_state.menu_active)
    {
        if (osd_banner_active && (time_us_64() - osd_banner_start_us) >= OSD_BANNER_TIMEOUT_US)
        {
            osd_banner_active = false;
            osd_hide();
        }

        osd_buttons_update();

        if (osd_buttons_apply_release_block())
            return;

        bool open_menu = osd_button_pressed(0) || osd_button_pressed(1) || osd_button_pressed(2);

        if (open_menu)
        {
            osd_banner_active = false;
            osd_state.menu_active = true;
            osd_font = osd_font_style_1;
            osd_mode.x = 0;
            osd_mode.y = 0;
            osd_mode.columns = OSD_COLUMNS;
            osd_mode.rows = OSD_ROWS;
            osd_mode.border_enabled = true;
            osd_mode.full_width = false;
            osd_mode.width = osd_mode.columns * OSD_FONT_WIDTH;
            osd_mode.height = osd_mode.rows * OSD_FONT_HEIGHT;
            osd_mode.buffer_size = osd_mode.width * osd_mode.height / 2;

            osd_set_position();

            osd_show();
            // Always require a full release after opening to avoid immediate
            // repeat navigation or accidental activation in the first frame.
            osd_block_buttons_until_release();
            osd_clear_pressed_buttons();
        }
        return;
    }

    // Menu is active from here
    // Update button states
    osd_buttons_update();

    if (osd_buttons_apply_release_block())
    {
        // Keep rendering while input is blocked so menu appears immediately.
        osd_flush_render();
        return;
    }

    // Check for menu timeout
    {
        uint64_t current_time = time_us_64();

        if ((current_time - osd_state.last_activity_time) > OSD_MENU_TIMEOUT_US)
        {
            osd_menu_hide();
            return;
        }
    }

    // Get menu item count based on current menu
    {
        uint8_t max_items;
        if (osd_menu.current_menu == MENU_TYPE_MAIN)
            max_items = MAIN_ITEM_COUNT - 1;
        else if (osd_menu.current_menu == MENU_TYPE_OUTPUT)
            max_items = 6; // Output menu: 0-6 (7 items: mode, scanlines, scandoubler, genlock, buffering, frame blend, back)
        else if (osd_menu.current_menu == MENU_TYPE_CAPTURE)
            max_items = 3; // Capture menu: 0-3 (4 items: sync, 512x192, inversion, back)
        else if (osd_menu.current_menu == MENU_TYPE_IMAGE_ADJUST)
            max_items = 4; // Image adjust menu: 0-4 (5 items: H-POS, V-POS, DELAY, RESET, BACK)
        else if (osd_menu.current_menu == MENU_TYPE_MASK)
            max_items = 7; // Mask menu: 0-7 (8 items: F, SSI, KSI, I, R, G, B, BACK)
        else if (osd_menu.current_menu == MENU_TYPE_ABOUT)
            max_items = 0; // About menu: 0 (1 item: BACK)
        else
            max_items = 0;

        // Handle navigation buttons
        if (osd_button_pressed(0))
        {                          // UP button
            osd_update_activity(); // Reset timeout on user interaction
            if (osd_menu.current_menu == MENU_TYPE_OUTPUT && osd_menu_state.tuning_mode && osd_menu_state.selected_item == 0)
            { // Video mode adjustment
                osd_adjust_video_mode(1);
                osd_state.needs_redraw = true;
            }
            else if (osd_menu.current_menu == MENU_TYPE_IMAGE_ADJUST && osd_menu_state.tuning_mode && osd_menu_state.selected_item < 3)
            { // Parameter adjustment mode - increase parameter value
                osd_adjust_image_parameter(osd_menu_state.selected_item, 1);
                osd_state.needs_redraw = true;
            }
            else
            { // Menu navigation mode - move selection up
                if (osd_menu_state.selected_item > 0)
                {
                    osd_menu_state.selected_item--;
                    osd_state.needs_redraw = true;
                }
            }

            osd_buttons.up_pressed = false;
        }
        if (osd_button_pressed(1))
        {                          // DOWN button
            osd_update_activity(); // Reset timeout on user interaction
            if (osd_menu.current_menu == MENU_TYPE_OUTPUT && osd_menu_state.tuning_mode && osd_menu_state.selected_item == 0)
            { // Video mode adjustment
                osd_adjust_video_mode(-1);
                osd_state.needs_redraw = true;
            }
            else if (osd_menu.current_menu == MENU_TYPE_IMAGE_ADJUST && osd_menu_state.tuning_mode && osd_menu_state.selected_item < 3)
            { // Parameter adjustment mode - decrease parameter value
                osd_adjust_image_parameter(osd_menu_state.selected_item, -1);
                osd_state.needs_redraw = true;
            }
            else
            { // Menu navigation mode - move selection down
                if (osd_menu_state.selected_item < max_items)
                {
                    osd_menu_state.selected_item++;
                    osd_state.needs_redraw = true;
                }
            }

            osd_buttons.down_pressed = false;
        }

        // Handle selection in different menus
        if (osd_button_pressed(2))
        {                          // SEL button for item selection
            osd_update_activity(); // Reset timeout on user interaction
            bool menu_changed = false;

            if (osd_menu.current_menu == MENU_TYPE_MAIN)
            {
                // Main menu selection
                if (osd_menu_state.selected_item == MAIN_ITEM_OUTPUT)
                { // Output Settings
                    menu_changed = osd_menu_enter_submenu(MENU_TYPE_OUTPUT);
                }
                else if (osd_menu_state.selected_item == MAIN_ITEM_CAPTURE)
                { // Capture Settings
                    menu_changed = osd_menu_enter_submenu(MENU_TYPE_CAPTURE);
                }
                else if (osd_menu_state.selected_item == MAIN_ITEM_IMAGE_ADJ)
                { // Image Adjust
                    menu_changed = osd_menu_enter_submenu(MENU_TYPE_IMAGE_ADJUST);
                }
                else if (osd_menu_state.selected_item == MAIN_ITEM_ABOUT)
                { // About
                    menu_changed = osd_menu_enter_submenu(MENU_TYPE_ABOUT);
                }
                else if (osd_menu_state.selected_item == MAIN_ITEM_SAVE)
                { // Save
                    stop_video_output();
                    save_settings(&settings);
                    osd_menu_hide();
                    menu_changed = true;
                    start_video_output(active_video_output);
                }
                else if (osd_menu_state.selected_item == MAIN_ITEM_EXIT)
                { // Exit without saving
                    osd_menu_hide();
                    menu_changed = true;
                }
            }
            else if (osd_menu.current_menu == MENU_TYPE_OUTPUT)
            {                                // Output submenu selection
                uint8_t back_item_index = 6; // 7 items (mode, scanlines, scandoubler, genlock, buffering, frame blend, back)
                bool sc_vga = (settings.video_out_type == VGA && settings.scandoubler_mode);

                if (osd_menu_state.selected_item == back_item_index)
                { // Back to Main
                    menu_changed = osd_menu_go_back();
                }
                else if (osd_menu_state.selected_item == 0 && !sc_vga)
                { // Video mode selection - enter/exit tuning mode
                    if (osd_menu_state.tuning_mode)
                    { // Exit tuning mode and apply video mode change
                        // Only restart if mode has changed
                        if (active_video_output == settings.video_out_type &&
                            osd_menu_state.original_video_mode != settings.video_out_mode)
                        {
                            stop_video_output();
                            // Update the horizontal and vertical shift values for the new video mode
                            settings.shX = video_modes[settings.video_out_mode]->shX;
                            settings.shY = video_modes[settings.video_out_mode]->shY;
                            start_video_output(active_video_output);
                        }
                        osd_menu_state.tuning_mode = false;
                    }
                    else
                    { // Enter tuning mode - store original mode
                        osd_menu_state.original_video_mode = settings.video_out_mode;
                        osd_menu_state.tuning_mode = true;
                    }
                    osd_state.needs_redraw = true;
                }
                else if (osd_menu_state.selected_item == 1)
                { // Scanlines - toggle
                    // Only allow toggle for VGA and when scanlines are supported
                    bool scanlines_supported = false;

                    if (settings.video_out_type == VGA)
                    {
#ifdef SCANLINES_ENABLE_LOW_RES
                        // When SCANLINES_ENABLE_LOW_RES is defined, scanlines are supported for all div values
                        scanlines_supported = true;
#else
                        // When SCANLINES_ENABLE_LOW_RES is not defined, support div 3 and 4 (plus VGA scandoubler)
                        uint8_t div = video_modes[settings.video_out_mode]->div;
                        scanlines_supported = (div == 3 || div == 4 || settings.scandoubler_mode);
#endif
                    }

                    if (scanlines_supported)
                    {
                        settings.scanlines_mode = !settings.scanlines_mode;
                        set_scanlines_mode();
                        osd_state.needs_redraw = true;
                        menu_changed = true;
                    }
                }
                else if (osd_menu_state.selected_item == 2)
                { // True line scandoubler - VGA 576p@50 genlock toggle
                    if (settings.video_out_type == VGA)
                    {
                        volatile uint8_t *raw_sc = (volatile uint8_t *)&settings.scandoubler_mode;
                        uint8_t next_sc = (*raw_sc == 0) ? 1 : 0;
                        *raw_sc = next_sc;
                        apply_scandoubler_mode(next_sc != 0);
                        osd_state.needs_redraw = true;
                        menu_changed = true;
                    }
                }
                else if (osd_menu_state.selected_item == 3 && sc_vga)
                { // Genlock mode - cycle (read by the output every frame, no restart)
                    genlock_pos_t pos = settings.scandoubler_genlock_pos;
                    settings.scandoubler_genlock_pos = (pos >= SCANDOUBLER_GENLOCK_POS_MAX) ? SCANDOUBLER_GENLOCK_POS_MIN : pos + 1;
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
                else if (osd_menu_state.selected_item == 4 && !sc_vga)
                { // Buffering - toggle between X1 and X3
                    settings.buffering_mode = !settings.buffering_mode;
                    extern void set_buffering_mode(bool);
                    set_buffering_mode(settings.buffering_mode);
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
                else if (osd_menu_state.selected_item == 5)
                { // Frame blend - cycle OFF / MIX (and LINES / DOTS with the scandoubler)
                    settings.frame_blend = next_frame_blend_mode(settings.frame_blend);
                    if (active_capture_mode != CAP_MODE_MONO)
                        apply_frame_blend_mode(settings.frame_blend != FRAME_BLEND_OFF);
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
            }
            else if (osd_menu.current_menu == MENU_TYPE_CAPTURE)
            {                                // Capture submenu selection
                uint8_t back_item_index = 3; // 4 items: SYNC, 512X192, INVERSION, BACK

                if (osd_menu_state.selected_item == back_item_index)
                { // Back to Main
                    menu_changed = osd_menu_go_back();
                }
                else if (osd_menu_state.selected_item == 0)
                { // Sync - toggle between COMPOSITE and SEPARATE
                    volatile uint8_t *raw_sync = (volatile uint8_t *)&settings.video_sync_mode;
                    uint8_t next_sync = (*raw_sync == 0) ? 1 : 0;
                    *raw_sync = next_sync;
                    set_video_sync_mode(next_sync != 0);
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
                else if (osd_menu_state.selected_item == 1)
                { // 512x192 (14M MONO vs 14M/2 RGBI) toggle
                    volatile uint8_t *raw_allow = (volatile uint8_t *)&settings.allow_512x192;
                    uint8_t next_allow = (*raw_allow == 0) ? 1 : 0;
                    *raw_allow = next_allow;
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
                else if (osd_menu_state.selected_item == 2)
                { // Inversion - open pin inversion mask submenu
                    menu_changed = osd_menu_enter_submenu(MENU_TYPE_MASK);
                }
            }
            else if (osd_menu.current_menu == MENU_TYPE_MASK)
            {                                // Mask submenu selection
                uint8_t back_item_index = 7; // 8 items: F, SSI, KSI, I, R, G, B, BACK

                if (osd_menu_state.selected_item == back_item_index)
                { // Back to Capture
                    menu_changed = osd_menu_go_back();
                }
                else
                { // Toggle selected pin inversion bit
                    uint8_t bit_pos = mask_bit_positions[osd_menu_state.selected_item];
                    uint8_t bit_mask = (uint8_t)(1u << bit_pos);
                    set_pin_inversion_mask(settings.pin_inversion_mask ^ bit_mask);
                    osd_state.needs_redraw = true;
                    menu_changed = true;
                }
            }
            else if (osd_menu.current_menu == MENU_TYPE_IMAGE_ADJUST)
            {                                // Image adjust submenu selection
                uint8_t back_item_index = 4; // 5 items: H-POS, V-POS, DELAY, RESET, BACK

                if (osd_menu_state.selected_item == back_item_index)
                { // Back to Main
                    menu_changed = osd_menu_go_back();
                }
                else if (osd_menu_state.selected_item == 3)
                { // Reset to defaults for active mode
                    if (active_capture_mode == CAP_MODE_MONO)
                    {
                        set_capture_shX(shX_MONO_DEF);
                        set_capture_shY(shY_MONO_DEF);
                        set_capture_delay(DELAY_MONO_DEF);
                    }
                    else
                    {
                        set_capture_shX(shX_DEF);
                        set_capture_shY(shY_DEF);
                        set_capture_delay(DELAY_DEF);
                    }
                    osd_state.needs_redraw = true;
                    osd_menu_hide(); // Hide menu after resetting to defaults
                    menu_changed = true;
                }
                else if (osd_menu_state.selected_item < 3)
                { // Adjustable parameters (0-2)
                    // Toggle tuning mode for adjustable parameters
                    osd_menu_state.tuning_mode = !osd_menu_state.tuning_mode;
                    osd_state.needs_redraw = true;
                }
            }
            else if (osd_menu.current_menu == MENU_TYPE_ABOUT)
            { // About submenu - only BACK button
                if (osd_menu_state.selected_item == 0)
                { // Back to Main
                    menu_changed = osd_menu_go_back();
                }
            }
            else
            { // If we're in an unknown menu or want to close, toggle off
                osd_menu_toggle();
                menu_changed = true;
            }

            if (menu_changed)
                osd_block_buttons_until_release();

            osd_buttons.sel_pressed = false;
        }

        static capture_mode_t last_cap_mode = CAP_MODE_RGBI;
        if (last_cap_mode != active_capture_mode)
        {
            last_cap_mode = active_capture_mode;
            osd_state.needs_redraw = true;
        }

        osd_flush_render();
    }
}

void osd_menu_toggle()
{
    if (osd_state.menu_active)
        osd_menu_hide();
    else
    {
        osd_show();
        osd_state.menu_active = true;
    }
}

// Compute fg/bg colors for a menu row.
// selected: whether this row is the current selection
// tuning:   whether this row is in tuning (adjustment) mode
// color:    the base text color (OSD_COLOR_TEXT or OSD_COLOR_DIMMED)
static inline void menu_item_colors(bool selected, bool tuning, uint8_t color, uint8_t *fg, uint8_t *bg)
{
    if (selected && tuning)
    {
        *fg = OSD_COLOR_TEXT;
        *bg = OSD_COLOR_SELECTED;
    }
    else if (selected)
    {
        *fg = (color == OSD_COLOR_DIMMED) ? OSD_COLOR_TEXT : OSD_COLOR_BACKGROUND;
        *bg = color;
    }
    else
    {
        *fg = color;
        *bg = OSD_COLOR_BACKGROUND;
    }
}

// Menu rendering functions
static void render_main_menu()
{
    const char *items[] = {
        "OUTPUT SETTINGS",
        "CAPTURE SETTINGS",
        "IMAGE ADJUST",
        "ABOUT",
        "SAVE",
        "EXIT"};

    for (int i = 0; i < MAIN_ITEM_COUNT; i++)
    {
        uint8_t row = OSD_MENU_START_ROW + i;
        uint8_t fg_color, bg_color;
        menu_item_colors(i == osd_menu_state.selected_item, false, OSD_COLOR_TEXT, &fg_color, &bg_color);

        if (i < MAIN_ITEM_ABOUT)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-16s >", items[i]);
        else
            osd_text_print(row, 2, items[i], fg_color, bg_color, 0);
    }
}

static void render_output_menu()
{
    osd_text_print_centered(OSD_SUBTITLE_ROW, "OUTPUT SETTINGS", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    const char *mode_names_dvi[] = {
        "640X480@60",
        "720X576@50",
    };
    const char *mode_names_vga[] = {
        "640X480@60",
        "768X576@60",
        "800X600@60",
        "1024X768@60  D3",
        "1024X768@60  D4",
        "1280X1024@60 D3",
        "1280X1024@60 D4",
    };
    const char *frame_blend_names[] = {
        "OFF",
        "MIX",
        "MIX 3:1",
        "LINES",
        "LINES 3:1",
        "DOTS",
        "DOTS 3:1",
        "PATTERN",
    };
    const char *genlock_pos_names[] = {
        "CLOCK",
        "V FRONT",
        "V SYNC",
        "LAST LINE",
    };
    const char *current_mode_name = "UNKNOWN";
    bool sc_vga = (settings.video_out_type == VGA && settings.scandoubler_mode);

    for (int i = 0; i < 7; i++)
    {
        uint8_t row = OSD_MENU_START_ROW + i;
        uint8_t color = OSD_COLOR_TEXT;
        uint8_t fg_color, bg_color;

        if (i == 0 && sc_vga)
            color = OSD_COLOR_DIMMED;
        else if (i == 1)
        {
            if (settings.video_out_type == DVI)
                color = OSD_COLOR_DIMMED;
            else if (settings.video_out_type == VGA)
            {
#ifndef SCANLINES_ENABLE_LOW_RES
                uint8_t div = video_modes[settings.video_out_mode]->div;

                if (div != 3 && div != 4 && !settings.scandoubler_mode)
                    color = OSD_COLOR_DIMMED;
#endif
            }
        }
        else if (i == 2 && settings.video_out_type == DVI)
            color = OSD_COLOR_DIMMED;
        else if (i == 3 && !sc_vga)
            color = OSD_COLOR_DIMMED;
        else if (i == 4 && sc_vga)
            color = OSD_COLOR_DIMMED;
        else if (i == 5 && active_capture_mode == CAP_MODE_MONO)
            color = OSD_COLOR_DIMMED;

        menu_item_colors(i == osd_menu_state.selected_item, i == 0 && !sc_vga && osd_menu_state.tuning_mode, color, &fg_color, &bg_color);

        if (i == 0)
        {
            if (sc_vga)
                current_mode_name = "576P@50 GENLOCK";
            else if (settings.video_out_type == DVI)
            {
                if (settings.video_out_mode == MODE_640x480_60Hz)
                    current_mode_name = mode_names_dvi[0];
                else if (settings.video_out_mode == MODE_720x576_50Hz)
                    current_mode_name = mode_names_dvi[1];
            }
            else
            {
                if (settings.video_out_mode == MODE_640x480_60Hz)
                    current_mode_name = mode_names_vga[0];
                else if (settings.video_out_mode == MODE_768x576_60Hz)
                    current_mode_name = mode_names_vga[1];
                else if (settings.video_out_mode == MODE_800x600_60Hz)
                    current_mode_name = mode_names_vga[2];
                else if (settings.video_out_mode == MODE_1024x768_60Hz_d3)
                    current_mode_name = mode_names_vga[3];
                else if (settings.video_out_mode == MODE_1024x768_60Hz_d4)
                    current_mode_name = mode_names_vga[4];
                else if (settings.video_out_mode == MODE_1280x1024_60Hz_d3)
                    current_mode_name = mode_names_vga[5];
                else if (settings.video_out_mode == MODE_1280x1024_60Hz_d4)
                    current_mode_name = mode_names_vga[6];
            }

            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-6s %s", "MODE", current_mode_name);
        }
        else if (i == 1)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-11s %s", "SCANLINES", settings.scanlines_mode ? "ON" : "OFF");
        else if (i == 2)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-11s %s", "SCANDOUBLER", settings.scandoubler_mode ? "ON" : "OFF");
        else if (i == 3)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-11s %s", "GENLOCK", genlock_pos_names[settings.scandoubler_genlock_pos]);
        else if (i == 4)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-11s %s", "BUFFERING", settings.buffering_mode ? "X3" : "X1");
        else if (i == 5)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-11s %s", "FRAME BLEND", frame_blend_names[settings.frame_blend]);
        else if (i == 6)
            osd_text_print(row, 2, "< BACK TO MAIN", fg_color, bg_color, 0);

        if (i == 0 && !sc_vga && i == osd_menu_state.selected_item && osd_menu_state.tuning_mode)
            osd_text_set_char(row, 1, '>', fg_color, bg_color);
    }
}

static void render_capture_menu()
{
    osd_text_print_centered(OSD_SUBTITLE_ROW, "CAPTURE SETTINGS", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    for (int i = 0; i < 4; i++)
    {
        uint8_t row = OSD_MENU_START_ROW + i;
        uint8_t fg_color, bg_color;

        menu_item_colors(i == osd_menu_state.selected_item, false, OSD_COLOR_TEXT, &fg_color, &bg_color);

        if (i == 0)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-13s %s", "SYNC", settings.video_sync_mode ? "SEPARATE" : "COMPOSITE");
        else if (i == 1)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-13s %s", "512x192", settings.allow_512x192 ? "ALLOW" : "DENY");
        else if (i == 2)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-13s %s", "INVERSION", ">");
        else if (i == 3)
            osd_text_print(row, 2, "< BACK TO MAIN", fg_color, bg_color, 0);
    }
}

static void render_mask_menu()
{
    osd_text_print_centered(OSD_SUBTITLE_ROW, "PIN INVERSION MASK", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    const char *mask_items[] = {
        "F   (FREQ)",
        "SSI (HSYNC)",
        "KSI (VSYNC)",
        "I   (BRIGHT)",
        "R   (RED)",
        "G   (GREEN)",
        "B   (BLUE)",
    };

    for (int i = 0; i < 8; i++)
    {
        uint8_t row = OSD_MENU_START_ROW + i;
        uint8_t fg_color, bg_color;

        menu_item_colors(i == osd_menu_state.selected_item, false, OSD_COLOR_TEXT, &fg_color, &bg_color);

        if (i < 7)
        {
            uint8_t bit_pos = mask_bit_positions[i];
            bool bit_value = (settings.pin_inversion_mask >> bit_pos) & 1;
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-12s %s", mask_items[i], bit_value ? "ON" : "OFF");
        }
        else
            osd_text_print(row, 2, "< BACK TO CAPTURE", fg_color, bg_color, 0);
    }
}

static void render_image_adjust_menu()
{
    osd_text_print_centered(OSD_SUBTITLE_ROW, "IMAGE ADJUST", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    int16_t h_pos = (active_capture_mode == CAP_MODE_MONO) ? (shX_MONO_MAX - settings.shX_mono) : (shX_MAX - settings.shX);
    int16_t v_pos = (active_capture_mode == CAP_MODE_MONO) ? settings.shY_mono : settings.shY;
    int8_t dly = (active_capture_mode == CAP_MODE_MONO) ? settings.delay_mono : settings.delay;

    for (int i = 0; i < 5; i++)
    {
        uint8_t row = OSD_MENU_START_ROW + i;
        uint8_t color = OSD_COLOR_TEXT;
        uint8_t fg_color, bg_color;

        menu_item_colors(i == osd_menu_state.selected_item, i < 3 && osd_menu_state.tuning_mode, color, &fg_color, &bg_color);

        if (i == 0)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-9s %d", "H_POS", h_pos);
        else if (i == 1)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-9s %d", "V_POS", v_pos);
        else if (i == 2)
            osd_text_printf(row, 2, fg_color, bg_color, 0, "%-9s %d", "DELAY", dly);
        else if (i == 3)
            osd_text_print(row, 2, "RESET TO DEFAULTS", fg_color, bg_color, 0);
        else if (i == 4)
            osd_text_print(row, 2, "< BACK TO MAIN", fg_color, bg_color, 0);

        if (i < 3 && i == osd_menu_state.selected_item && osd_menu_state.tuning_mode)
            osd_text_set_char(row, 1, '>', fg_color, bg_color);
    }
}

static void render_about_menu()
{
    osd_text_print_centered(OSD_SUBTITLE_ROW, "ABOUT", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    osd_text_printf(OSD_MENU_START_ROW, 2, OSD_COLOR_TEXT, OSD_COLOR_BACKGROUND, 0, "VERSION   %s", FW_VERSION);
    osd_text_printf(OSD_MENU_START_ROW + 1, 2, OSD_COLOR_TEXT, OSD_COLOR_BACKGROUND, 0, "BOARD     %s", HW_VERSION);

    osd_text_print_centered(OSD_MENU_START_ROW + 3, GIT_REPO_URL_1, OSD_COLOR_TEXT, OSD_COLOR_BACKGROUND, 0);
	osd_text_print_centered(OSD_MENU_START_ROW + 4, GIT_REPO_URL_2, OSD_COLOR_TEXT, OSD_COLOR_BACKGROUND, 0);

    uint8_t fg_color, bg_color;
    menu_item_colors(osd_menu_state.selected_item == 0, false, OSD_COLOR_TEXT, &fg_color, &bg_color);

    osd_text_print(OSD_MENU_START_ROW + 7, 2, "< BACK TO MAIN", fg_color, bg_color, 0);
}

static void render_bottom_input_status()
{
    uint8_t bottom_row = osd_mode.rows - 1;
    for (uint8_t col = 1; col < osd_mode.columns - 1; col++)
        osd_text_set_char(bottom_row, col, OSD_CHAR_BORDER_HB, OSD_COLOR_BORDER, OSD_COLOR_BACKGROUND);

    const char *input_str;
    if (active_capture_mode == CAP_MODE_MONO)
        input_str = " Input: 14M MONO ";
    else if (active_capture_mode == CAP_MODE_RGBI_3_5M)
        input_str = " Input: 3.5M RGBI ";
    else if (active_capture_mode == CAP_MODE_RGBI_14M_DIV2)
        input_str = " Input: 14M/2 RGBI ";
    else
        input_str = " Input: 7M RGBI ";
    uint8_t len = (uint8_t)strlen(input_str);
    uint8_t start_col = (osd_mode.columns - len) / 2;

    for (uint8_t i = 0; i < len; i++)
        osd_text_set_char(bottom_row, start_col + i, (uint8_t)input_str[i], OSD_COLOR_INPUT, OSD_COLOR_BACKGROUND);
}

void osd_update_text_buffer()
{ // Clear text buffer
    osd_clear_text_buffer();

    // Draw header
    const char *title = settings.video_out_type == VGA ? " ZX RGBI TO VGA " : " ZX RGBI TO HDMI ";

    osd_text_print_centered(OSD_SUBTITLE_ROW, "SETUP MENU", OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND, 0);

    // Render menu based on current menu type
    switch (osd_menu.current_menu)
    {
    case MENU_TYPE_MAIN:
        render_main_menu();
        break;

    case MENU_TYPE_OUTPUT:
        render_output_menu();
        break;

    case MENU_TYPE_CAPTURE:
        render_capture_menu();
        break;

    case MENU_TYPE_IMAGE_ADJUST:
        render_image_adjust_menu();
        break;

    case MENU_TYPE_MASK:
        render_mask_menu();
        break;

    case MENU_TYPE_ABOUT:
        render_about_menu();
        break;
    }

    // Draw top title over top border
    for (uint8_t col = 1; col < osd_mode.columns - 1; col++)
        osd_text_set_char(OSD_TITLE_ROW, col, OSD_CHAR_BORDER_HT, OSD_COLOR_BORDER, OSD_COLOR_BACKGROUND);
    {
        uint8_t title_len = (uint8_t)strlen(title);
        uint8_t start_col = (osd_mode.columns - title_len) / 2;
        for (uint8_t i = 0; i < title_len; i++)
            osd_text_set_char(OSD_TITLE_ROW, start_col + i, (uint8_t)title[i], OSD_COLOR_TITLE, OSD_COLOR_BACKGROUND);
    }

    render_bottom_input_status();
}

void osd_adjust_image_parameter(uint8_t param_index, int8_t direction)
{
    bool is_mono = (active_capture_mode == CAP_MODE_MONO);

    switch (param_index)
    {
    case 0: // Horizontal Position (shX)
        if (is_mono)
        {
            if (direction > 0 && settings.shX_mono > shX_MONO_MIN)
                set_capture_shX(settings.shX_mono - 1);
            else if (direction < 0 && settings.shX_mono < shX_MONO_MAX)
                set_capture_shX(settings.shX_mono + 1);
        }
        else
        {
            if (direction > 0 && settings.shX > shX_MIN)
                set_capture_shX(settings.shX - 1);
            else if (direction < 0 && settings.shX < shX_MAX)
                set_capture_shX(settings.shX + 1);
        }
        break;

    case 1: // Vertical Position (shY)
        if (is_mono)
        {
            if (direction > 0 && settings.shY_mono < shY_MONO_MAX)
                set_capture_shY(settings.shY_mono + 1);
            else if (direction < 0 && settings.shY_mono > shY_MONO_MIN)
                set_capture_shY(settings.shY_mono - 1);
        }
        else
        {
            if (direction > 0 && settings.shY < shY_MAX)
                set_capture_shY(settings.shY + 1);
            else if (direction < 0 && settings.shY > shY_MIN)
                set_capture_shY(settings.shY - 1);
        }
        break;

    case 2: // Delay
    {
        int8_t dly = is_mono ? settings.delay_mono : settings.delay;
        if (direction > 0 && dly < DELAY_MAX)
            set_capture_delay(dly + 1);
        else if (direction < 0 && dly > DELAY_MIN)
            set_capture_delay(dly - 1);
        break;
    }
    }
}

void osd_adjust_video_mode(int8_t direction)
{
    video_out_mode_t modes_dvi[] = {
        MODE_640x480_60Hz,
        MODE_720x576_50Hz,
    };
    video_out_mode_t modes_vga[] = {
        MODE_640x480_60Hz,
        MODE_768x576_60Hz,
        MODE_800x600_60Hz,
        MODE_1024x768_60Hz_d3,
        MODE_1024x768_60Hz_d4,
        MODE_1280x1024_60Hz_d3,
        MODE_1280x1024_60Hz_d4,
    };

    video_out_mode_t *modes;
    uint8_t mode_count;

    if (settings.video_out_type == DVI)
    {
        modes = modes_dvi;
        mode_count = count_of(modes_dvi);
    }
    else
    {
        modes = modes_vga;
        mode_count = count_of(modes_vga);
    }

    // Find current mode index
    int8_t current_index = -1;
    for (uint8_t i = 0; i < mode_count; i++)
        if (settings.video_out_mode == modes[i])
        {
            current_index = i;
            break;
        }

    // Default to first mode if current mode not found
    if (current_index == -1)
        current_index = 0;

    // Calculate new index with wrapping
    int8_t new_index = current_index + direction;

    if (new_index < 0)
        new_index = mode_count - 1; // Wrap to last mode
    else if (new_index >= mode_count)
        new_index = 0; // Wrap to first mode

    // Update mode in settings (don't apply yet - wait for SEL press)
    settings.video_out_mode = modes[new_index];
}