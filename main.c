/*
 * main.c - Bluetooth Audio Receiver Entry Point
 *
 * Initializes the CYW43 wireless subsystem, I2S audio output,
 * LED status feedback, and Bluetooth A2DP Sink. Then enters the
 * BTstack run loop which handles all Bluetooth events.
 *
 * Target: Raspberry Pi Pico 2 W (RP2350 + CYW43439)
 * DAC:    CJMCU-1334 (UDA1334A) via I2S on GPIO 16/17/18
 *
 * Copyright (C) 2024 - Licensed under GPLv3
 */

#include "btstack.h"
#include "hardware/watchdog.h"
#include "pico/cyw43_arch.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include <stdio.h>

#include "app_config.h"
#include "audio_engine.h"
#include "bt_audio.h"
#include "button_handler.h"
#include "i2s_output.h"
#include "led_status.h"

#if ENABLE_WATCHDOG
#define WATCHDOG_POLL_MS 1000

static repeating_timer_t watchdog_timer;
static uint32_t last_core1_heartbeat;

static bool watchdog_timer_handler(repeating_timer_t *timer) {
  (void)timer;
  const audio_engine_startup_state_t state = audio_engine_get_startup_state();
  const uint32_t hb = audio_engine_heartbeat();

  // This runs from a hardware alarm IRQ. Keep it non-blocking: no USB output,
  // allocations, or Bluetooth/CYW43 calls.
  if (state == AUDIO_ENGINE_STARTUP_NOT_STARTED ||
      state == AUDIO_ENGINE_STARTUP_WAITING_FOR_BT) {
    // HCI is still coming up; Core 1 is deliberately not running yet.
    watchdog_update();
  } else if (state == AUDIO_ENGINE_STARTUP_READY &&
             hb != last_core1_heartbeat) {
    last_core1_heartbeat = hb;
    watchdog_update();
  }
  return true;
}

static void watchdog_start(void) {
  last_core1_heartbeat = audio_engine_heartbeat();
  if (!add_repeating_timer_ms(-WATCHDOG_POLL_MS, watchdog_timer_handler, NULL,
                              &watchdog_timer)) {
    panic("[main] Failed to start watchdog timer");
  }
  watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
  printf("[main] Watchdog enabled (%u ms)\n", WATCHDOG_TIMEOUT_MS);
}
#endif

int main(void) {
  // Initialize stdio for USB debug output
  stdio_init_all();

  // Wait for USB enumeration
  sleep_ms(2000);

  puts(" ██▓███   ██▓ ▄████▄   ▒█████   ▄▄▄       █    ██ ▓█████▄  ██▓ ▒█████ "
       " ");
  puts("▓██░  ██▒▓██▒▒██▀ ▀█  ▒██▒  ██▒▒████▄     ██  ▓██▒▒██▀ ██▌▓██▒▒██▒  "
       "██▒");
  puts("▓██░ ██▓▒▒██▒▒▓█    ▄ ▒██░  ██▒▒██  ▀█▄  ▓██  ▒██░░██   █▌▒██▒▒██░  "
       "██▒");
  puts("▒██▄█▓▒ ▒░██░▒▓▓▄ ▄██▒▒██   ██░░██▄▄▄▄██ ▓▓█  ░██░░▓█▄   ▌░██░▒██   "
       "██░");
  puts("▒██▒ ░  ░░██░▒ ▓███▀ ░░ ████▓▒░ ▓█   ▓██▒▒▒█████▓ ░▒████▓ ░██░░ "
       "████▓▒░");
  puts("▒▓▒░ ░  ░░▓  ░ ░▒ ▒  ░░ ▒░▒░▒░  ▒▒   ▓▒█░░▒▓▒ ▒ ▒  ▒▒▓  ▒ ░▓  ░ "
       "▒░▒░▒░ ");
  puts("░▒ ░      ▒ ░  ░  ▒     ░ ▒ ▒░   ▒   ▒▒ ░░░▒░ ░ ░  ░ ▒  ▒  ▒ ░  ░ ▒ "
       "▒░ ");
  puts("░░        ▒ ░░        ░ ░ ░ ▒    ░   ▒    ░░░ ░ ░  ░ ░  ▒  ▒ ░░ ░ ░ ▒ "
       " ");
  puts("          ░  ░ ░          ░ ░        ░  ░   ░        ░     ░      ░ ░ "
       " ");
  puts("             ░                                   ░                   ");
  puts("======================================================================"
       "=");
  puts(" Bluetooth Audio Receiver (Pico 2 W + CJMCU-1334)");
  puts("======================================================================="
       "\n");

  if (watchdog_caused_reboot()) {
    printf("[main] Rebooted by watchdog\n");
  }

  // Initialize the CYW43 wireless subsystem
  // It must claim its PIO/DMA resources before the audio pipeline starts.
  printf("[main] Initializing CYW43...\n");
  if (cyw43_arch_init()) {
    printf("[main] ERROR: CYW43 init failed\n");
    return -1;
  }
  printf("[main] CYW43 initialized\n");

  // I2S uses PIO1, away from the CYW43 transport. Core 1 is launched here
  // (normal thread context), then waits for Bluetooth readiness before it
  // touches shared flash/I2S services.
  printf("[main] Initializing I2S output...\n");
  if (!i2s_output_init()) {
    printf("[main] FATAL: Failed to initialize I2S\n");
    return -1;
  }

  if (!audio_engine_init()) {
    printf("[main] FATAL: Failed to initialize audio engine\n");
    return -1;
  }

  printf("[main] Launching audio engine on Core 1 (waiting for BT)...\n");
  if (!audio_engine_launch_core1()) {
    panic("[main] Core 1 launch failed");
  }
  const absolute_time_t core1_deadline = make_timeout_time_ms(3000);
  while (audio_engine_get_startup_state() !=
         AUDIO_ENGINE_STARTUP_WAITING_FOR_BT) {
    if (absolute_time_diff_us(get_absolute_time(), core1_deadline) <= 0) {
      panic("[main] Core 1 did not reach waiting state");
    }
    tight_loop_contents();
  }

  // Initialize LED status feedback
  led_status_init();
  led_status_set(LED_STATE_OFF);

  // Initialize Bluetooth A2DP Sink + AVRCP
  printf("[main] Initializing Bluetooth audio...\n");
  if (!bt_audio_init()) {
    printf("[main] ERROR: Bluetooth audio init failed\n");
    return -1;
  }

  // Initialize Physical Buttons (Must be after bt_audio_init which initializes
  // BTstack run loop)
  button_handler_init();

  printf("[main] All systems initialized. Starting BTstack...\n");
  printf("[main] Waiting for Bluetooth connection...\n");

  hci_power_control(HCI_POWER_ON);

#if ENABLE_WATCHDOG
  watchdog_start();
#endif

  // Enter the BTstack run loop (does not return)
  btstack_run_loop_execute();

  // Should never reach here
  return 0;
}
