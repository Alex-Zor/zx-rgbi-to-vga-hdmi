#pragma once

extern volatile uint32_t frame_count;
extern volatile uint32_t measured_capture_freq_hz;
extern volatile uint32_t cap_line0_start_us;
extern volatile uint32_t cap_frame_period_us;
extern volatile int cap_y_s;
extern volatile bool capture_paused;

int16_t set_capture_shX(int16_t);
int16_t set_capture_shY(int16_t);
int8_t set_capture_delay(int8_t);
void set_pin_inversion_mask(uint8_t);
void set_video_sync_mode(bool);
void start_capture();
void stop_capture();
