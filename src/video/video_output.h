#pragma once

extern video_out_type_t active_video_output;
extern volatile bool video_output_blank;
extern volatile bool video_output_hidden;
extern uint64_t video_output_hidden_until;

video_out_type_t detect_video_output_type();
video_out_mode_t get_effective_video_out_mode();
void start_video_output(video_out_type_t);
void stop_video_output();
void set_scanlines_mode();
void apply_frame_blend_mode(bool);
uint8_t next_frame_blend_mode(uint8_t);
void apply_scandoubler_mode(bool);
void draw_welcome_screen(video_mode_t);
void draw_welcome_screen_h(video_mode_t);
void draw_no_signal(video_mode_t);