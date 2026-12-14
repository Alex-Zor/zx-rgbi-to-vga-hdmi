#pragma once

extern volatile uint32_t scandoubler_stat_frames;
extern volatile uint32_t scandoubler_stat_shorter;
extern volatile uint32_t scandoubler_stat_longer;
extern volatile uint32_t scandoubler_stat_relocks;
extern volatile int32_t scandoubler_stat_err_us;
extern volatile int32_t scandoubler_stat_err_min_us;
extern volatile int32_t scandoubler_stat_err_max_us;
extern volatile uint32_t scandoubler_stat_period_us;
extern volatile int32_t scandoubler_stat_target_lines;
extern volatile int32_t scandoubler_clock_trim;

void set_vga_scanlines_mode(bool);
void start_vga();
void stop_vga();