#pragma once

// Serial menu system for ZX RGB(I)/MONO to VGA/HDMI converter

// Menu print functions
void print_main_menu();
void print_video_out_menu();
void print_video_out_type_menu();
void print_scanlines_mode_menu();
void print_buffering_mode_menu();
void print_image_tuning_menu();
void print_scandoubler_timing_menu();
void print_test_menu();

// Configuration print functions
void print_video_out_type();
void print_video_out_mode();
void print_scanlines_mode();
void print_buffering_mode();
void print_input_capture_mode();
void print_capture_delay();
void print_x_offset();
void print_y_offset();
void print_scandoubler_timing();
void print_scandoubler_stats();
void print_dividers();
void print_settings();

// Main menu handling function
void handle_serial_menu();

// Utility functions
void print_byte_hex(uint8_t);
uint32_t string_to_int(const char *);
char get_menu_input(int);
