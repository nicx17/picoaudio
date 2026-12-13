// Core 1 audio pipeline: SBC decode, drift resampling, volume, UI tones, I2S.
// Core 1 is the only I2S producer; everything except
// audio_engine_core1_main() is called from core 0 and never blocks.

#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
  UI_SOUND_POWERUP,
  UI_SOUND_CONNECT,
  UI_SOUND_DISCONNECT,
  UI_SOUND_FORGET,
  UI_SOUND_COUNT,
} ui_sound_t;

// Core 0 uses this to distinguish a Core 1 startup failure from a normal
// audio-engine idle state. Keep the values stable: they are printed in the
// early-boot diagnostic before Bluetooth or the status LED is available.
typedef enum {
  AUDIO_ENGINE_STARTUP_NOT_STARTED = 0,
  AUDIO_ENGINE_STARTUP_WAITING_FOR_BT,
  AUDIO_ENGINE_STARTUP_INITIALIZING,
  AUDIO_ENGINE_STARTUP_READY,
  AUDIO_ENGINE_STARTUP_FLASH_LOCKOUT_FAILED,
  AUDIO_ENGINE_STARTUP_NO_I2S_POOL,
} audio_engine_startup_state_t;

bool audio_engine_init(void); // before launching core 1
bool audio_engine_launch_core1(void);
bool audio_engine_start(void);
void audio_engine_core1_main(void);

// Audible stream changed: core 1 drops queued frames and resets the decoder.
void audio_engine_begin_stream(void);
void audio_engine_end_stream(void);

bool audio_engine_push_sbc_frame(const uint8_t *frame, uint16_t length);

void audio_engine_set_volume(uint8_t avrcp_volume); // 0..127
void audio_engine_set_mute(bool muted);
void audio_engine_play_sound(ui_sound_t sound);

uint32_t audio_engine_heartbeat(void);
audio_engine_startup_state_t audio_engine_get_startup_state(void);
uint16_t audio_engine_nominal_latency_ms(void);

#endif // AUDIO_ENGINE_H
