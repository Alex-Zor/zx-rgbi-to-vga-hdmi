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

// scandoubler frame (shared by the VGA and DVI outputs): the nominal frame and where its genlock correction lines go
typedef struct
{
  int16_t v_sync_start; // V sync start line of the nominal frame
  int16_t corr;         // correction lines in this frame: > 0 inserted, < 0 removed
  int16_t line;         // nominal line repeated by the inserted lines, or the first removed one
} scandoubler_frame_t;

bool scandoubler_input_phase(uint32_t *period_us, int32_t *err_us);
int32_t scandoubler_nominal_lines(int32_t lines, uint32_t period_us);
int32_t scandoubler_relock_lines(int32_t lines, int32_t err_us);
void scandoubler_stat_frame(int32_t err_us, uint32_t period_us, int32_t lines);
void scandoubler_stat_reset();
void scandoubler_frame_setup(scandoubler_frame_t *frame, int32_t whole_frame, int32_t lines);

// nominal frame line of output line y: the correction lines repeat or skip nominal lines
static inline uint16_t scandoubler_frame_line(const scandoubler_frame_t *frame, uint16_t y)
{
  if (frame->corr > 0 && y > frame->line)
    return (y > frame->line + frame->corr) ? (y - frame->corr) : frame->line;
  if (frame->corr < 0 && y >= frame->line)
    return y - frame->corr;
  return y;
}

void set_vga_scanlines_mode(bool);
void start_vga();
void stop_vga();