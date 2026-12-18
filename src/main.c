/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on zx-rgbi-to-vga-hdmi (osemenyuk-114 / AlexEkb4ever / tchv71).
 * Modified by Alex-Zor (https://github.com/Alex-Zor), 2026.
 */
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"
#include "hardware/sync.h"
#include "hardware/vreg.h"

#include "g_config.h"
#include "led.h"
#include "rgb_capture.h"
#include "settings.h"
#include "v_buf.h"
#include "video_output.h"
#include "osd.h"
#include "osd_menu.h"
#include "serial_menu.h"

settings_t settings;

volatile bool start_core0 = false;

volatile bool stop_core1 = false;
volatile bool core1_inactive = false;

volatile bool restart_capture = false;
volatile bool capture_active = false;

static bool __no_inline_not_in_flash_func(read_bootsel_raw)(void)
{
  const uint cs_pin_index = 1;
  uint32_t flags = save_and_disable_interrupts();

  // Disable QSPI SS output drive briefly so BOOTSEL pull-down can be sampled from SRAM
  hw_write_masked(&ioqspi_hw->io[cs_pin_index].ctrl,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_VALUE_DISABLE << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  for (uint32_t i = 0; i < 256; ++i)
    __asm volatile("nop");

  bool pressed = !(sio_hw->gpio_hi_in & (1u << cs_pin_index));

  hw_write_masked(&ioqspi_hw->io[cs_pin_index].ctrl,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_VALUE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  restore_interrupts_from_disabled(flags);
  return pressed;
}

static bool read_bootsel_button(void)
{
  stop_core1 = true;
  __dmb();

  while (!core1_inactive)
    tight_loop_contents();

  bool pressed = read_bootsel_raw();

  stop_core1 = false;
  core1_inactive = false;
  __dmb();

  return pressed;
}

static void handle_bootsel_button(void)
{
  static uint32_t last_poll_ms = 0;
  static uint32_t last_toggle_ms = 0;
  static bool prev_pressed = false;

  uint32_t now_ms = to_ms_since_boot(get_absolute_time());
  if ((now_ms - last_poll_ms) < 25u)
    return;
  last_poll_ms = now_ms;

  bool pressed = read_bootsel_button();
  if (pressed && !prev_pressed && (now_ms - last_toggle_ms) >= 150u)
  {
    last_toggle_ms = now_ms;

    if (active_capture_mode != CAP_MODE_MONO)
    {
      settings.frame_blend = next_frame_blend_mode(settings.frame_blend);
      apply_frame_blend_mode(settings.frame_blend != FRAME_BLEND_OFF);
      if (!capture_active)
        draw_no_signal(*(video_modes[get_effective_video_out_mode()]));
    }

    if (osd_state.menu_active)
    {
      osd_state.needs_redraw = true;
    }
    else
    {
      static const char *blend_msgs[] = {"FRAME BLEND: OFF", "FRAME BLEND: MIX", "FRAME BLEND: MIX 3:1", "FRAME BLEND: LINES", "FRAME BLEND: LINES 3:1", "FRAME BLEND: DOTS", "FRAME BLEND: DOTS 3:1", "FRAME BLEND: PATTERN"};
      const char *msg;
      if (active_capture_mode == CAP_MODE_MONO)
        msg = "BLEND N/A (14M MONO)";
      else
        msg = (frame_blend_active || scandoubler_blend_active) ? blend_msgs[settings.frame_blend] : blend_msgs[FRAME_BLEND_OFF];
      osd_show_status_banner(msg);
    }
  }

  prev_pressed = pressed;
}

void setup()
{
  vreg_set_voltage(VREG_VOLTAGE_1_30);
  sleep_ms(100);

  stdio_init_all();

  load_settings(&settings);

  settings.video_out_type = detect_video_output_type();
  check_settings(&settings);
  active_video_output = settings.video_out_type;

  set_buffering_mode(settings.buffering_mode);
  set_scandoubler_mode(settings.scandoubler_mode && (settings.video_out_type == VGA));
  set_frame_blend_mode(settings.frame_blend);

  // Initialize LED before video output so WS2812 PIO program claims offset 0 on PIO0
  led_init();

  draw_welcome_screen(*(video_modes[get_effective_video_out_mode()]));
  set_scanlines_mode();
  start_video_output(settings.video_out_type);

  osd_init();

  start_core0 = true;
}

void loop()
{
  if (detected_capture_mode != active_capture_mode)
  {
    capture_mode_t new_mode = detected_capture_mode;
    bool was_mono = (active_capture_mode == CAP_MODE_MONO);
    bool is_mono = (new_mode == CAP_MODE_MONO);

    if (was_mono != is_mono)
    {
      stop_video_output();
      capture_paused = true;
      __dmb();
      active_capture_mode = new_mode;
      set_frame_blend_mode(settings.frame_blend);
      __dmb();

      restart_capture = true;
      __dmb();
      while (restart_capture)
        tight_loop_contents();

      start_video_output(active_video_output);
    }
    else
    {
      video_output_blank = true;
      capture_paused = true;
      __dmb();
      active_capture_mode = new_mode;
      __dmb();

      restart_capture = true;
      __dmb();
      while (restart_capture)
        tight_loop_contents();

      video_output_blank = false;
    }

    if (osd_state.menu_active)
      osd_state.needs_redraw = true;
  }

  // the output hidden for a screen capture comes back once the host stops asking for frames
  if (video_output_hidden && time_us_64() > video_output_hidden_until)
    video_output_hidden = false;

  osd_update();
  handle_bootsel_button();

  if (!osd_state.visible)
    handle_serial_menu();
}

void setup1()
{
  while (!start_core0)
    sleep_ms(10);

  start_capture();
}

void __not_in_flash_func(loop1())
{
  uint32_t frame_count_tmp1 = frame_count;

  for (int i = 0; i < 100 && !stop_core1 && !restart_capture; i++)
    sleep_ms(1);

  if (restart_capture)
  {
    stop_capture();
    clear_video_buffers();
    start_capture();
    restart_capture = false;
    __dmb();
    return;
  }

  if (frame_count > 1)
  {
    static uint8_t no_signal_cnt = 0;

    led_put(LED_G, ((frame_count & 0x20) && capture_active) ? 16 : 0);

    if (frame_count == frame_count_tmp1)
    {
      if (capture_active && ++no_signal_cnt >= 3)
      {
        capture_active = false;
        no_signal_cnt = 0;
        draw_no_signal(*(video_modes[get_effective_video_out_mode()]));
      }
    }
    else
    {
      no_signal_cnt = 0;
      if (!capture_active)
        capture_active = true;
    }
  }

  if (stop_core1)
  {
    uint32_t ints = save_and_disable_interrupts();
    core1_inactive = true;
    __dmb();

    while (core1_inactive)
      __dmb();

    restore_interrupts_from_disabled(ints);
  }
}

void main1()
{
  setup1();

  while (1)
    loop1();
}

int main()
{
  multicore_launch_core1(main1);

  setup();

  while (1)
    loop();
}
