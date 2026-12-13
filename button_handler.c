#include "button_handler.h"
#include "app_config.h"
#include "bt_audio.h"
#include "btstack.h"
#include "pico/stdlib.h"
#include <stdio.h>

#define POLL_MS            5
#define DEBOUNCE_POLLS     2
#define REPEAT_DELAY_MS    400
#define REPEAT_INTERVAL_MS 150

typedef struct {
  uint gpio;
  void (*on_press)(void);
  void (*on_long_press)(void); // if set, on_press fires on a short release
  bool repeat;                 // repeat on_press while held

  bool pressed;
  uint8_t debounce_count;
  bool long_fired;
  uint32_t held_ms;
  uint32_t next_repeat_ms;
} button_t;

static button_t buttons[] = {
    {.gpio = BTN_GPIO_PLAY_PAUSE, .on_press = bt_audio_cmd_play_pause},
    {.gpio = BTN_GPIO_MUTE, .on_press = bt_audio_cmd_mute},
    {.gpio = BTN_GPIO_VOL_UP, .on_press = bt_audio_cmd_vol_up, .repeat = true},
    {.gpio = BTN_GPIO_VOL_DOWN,
     .on_press = bt_audio_cmd_vol_down,
     .repeat = true},
    {.gpio = BTN_GPIO_NEXT, .on_press = bt_audio_cmd_next},
    {.gpio = BTN_GPIO_PREV, .on_press = bt_audio_cmd_prev},
    {.gpio = BTN_GPIO_PAIRING,
     .on_press = bt_audio_cmd_pairing,
     .on_long_press = bt_audio_cmd_forget_devices},
};
#define NUM_BUTTONS (sizeof(buttons) / sizeof(buttons[0]))

static btstack_timer_source_t button_timer;

static void on_edge(button_t *b) {
  printf("[btn] GPIO %u is now %s\n", b->gpio,
         b->pressed ? "PRESSED" : "RELEASED");

  if (b->pressed) {
    b->held_ms = 0;
    b->long_fired = false;
    b->next_repeat_ms = REPEAT_DELAY_MS;
    if (!b->on_long_press) b->on_press();
  } else if (b->on_long_press && !b->long_fired) {
    b->on_press();
  }
}

static void on_held(button_t *b) {
  b->held_ms += POLL_MS;

  if (b->repeat && b->held_ms >= b->next_repeat_ms) {
    b->next_repeat_ms += REPEAT_INTERVAL_MS;
    b->on_press();
  }

  if (b->on_long_press && !b->long_fired &&
      b->held_ms >= FORGET_DEVICES_HOLD_MS) {
    b->long_fired = true;
    b->on_long_press();
  }
}

static void button_timer_handler(btstack_timer_source_t *ts) {
  for (unsigned i = 0; i < NUM_BUTTONS; i++) {
    button_t *b = &buttons[i];
    const bool down = !gpio_get(b->gpio); // active low

    if (down == b->pressed) {
      b->debounce_count = 0;
      if (b->pressed) on_held(b);
    } else if (++b->debounce_count >= DEBOUNCE_POLLS) {
      b->debounce_count = 0;
      b->pressed = down;
      on_edge(b);
    }
  }

  btstack_run_loop_set_timer(ts, POLL_MS);
  btstack_run_loop_add_timer(ts);
}

void button_handler_init(void) {
  for (unsigned i = 0; i < NUM_BUTTONS; i++) {
    gpio_init(buttons[i].gpio);
    gpio_set_dir(buttons[i].gpio, GPIO_IN);
    gpio_pull_up(buttons[i].gpio);
  }

  btstack_run_loop_set_timer_handler(&button_timer, button_timer_handler);
  btstack_run_loop_set_timer(&button_timer, POLL_MS);
  btstack_run_loop_add_timer(&button_timer);
}
