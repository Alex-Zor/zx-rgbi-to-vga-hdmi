#pragma once

extern uint8_t *v_bufs[4];
extern volatile uint16_t rgbi_buf_w;
extern volatile uint16_t rgbi_buf_h;
extern volatile uint16_t rgbi_buf_stride;
extern volatile uint32_t rgbi_buf_sz;
extern volatile bool frame_blend_active;
extern volatile bool scandoubler_active;
extern volatile bool scandoubler_blend_active;

void *get_v_buf_out();
void get_v_buf_out_pair(uint8_t **curr_buf, uint8_t **prev_buf);
void *get_v_buf_in();
void *get_v_buf_preview();
void set_buffering_mode(bool);
void set_frame_blend_mode(bool);
void set_scandoubler_mode(bool);
void clear_video_buffers();