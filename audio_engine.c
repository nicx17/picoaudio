#include "audio_engine.h"

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/util/queue.h"

#include "btstack.h"
#include "btstack_resample.h"

#include "app_config.h"
#include "audio_util.h"
#include "i2s_output.h"

#define NUM_CHANNELS 2

// SBC frames (~2.9 ms each). Tuned for stability over latency.
#define OPTIMAL_FRAMES_MIN    30   // start/resume at ~87 ms buffered
#define OPTIMAL_FRAMES_MAX    50   // 1:1 playback between MIN and MAX
#define QUEUE_CAPACITY_FRAMES 120  // headroom for post-dropout bursts
#define RESAMPLE_NUDGE        0x40 // ~0.1%
#define TONE_BLOCK_FRAMES     128
#define I2S_CONSUMER_SAMPLES  (2 * 256) // pico_audio_i2s internal pool

typedef struct {
  uint8_t gen;
  uint8_t length;
  uint8_t data[SBC_MAX_FRAME_SIZE];
} sbc_frame_t;

_Static_assert(SBC_MAX_FRAME_SIZE <= 255, "length must fit in uint8_t");

// Shared with core 0. Each is written by one core only.
static queue_t sbc_queue;
static volatile uint8_t stream_gen;
static volatile uint8_t target_volume = 127;
static volatile bool soft_muted;
static volatile uint8_t sound_request;
static volatile uint32_t sound_request_seq;
static volatile uint32_t dropped_frames;
static volatile uint32_t heartbeat;
static volatile audio_engine_startup_state_t startup_state =
    AUDIO_ENGINE_STARTUP_NOT_STARTED;
static bool core1_started;
static volatile bool start_requested;

// Core 1 only. Buffers are static because core 1 has a 2 KB stack.
static btstack_sbc_decoder_bluedroid_t sbc_decoder_context;
static const btstack_sbc_decoder_t *sbc_decoder;
static btstack_resample_t resampler;
static audio_buffer_pool_t *pool;
static uint32_t current_gain_q16;
static bool fade_out_this_frame;
static uint32_t underruns;
static uint32_t last_frame_pcm_samples = SBC_MAX_PCM_FRAMES;
static sbc_frame_t core1_frame;
static int16_t upmix_buffer[SBC_MAX_PCM_FRAMES * NUM_CHANNELS];
static int16_t resample_buffer[(SBC_MAX_PCM_FRAMES + 16) * NUM_CHANNELS];
static const int16_t silence[TONE_BLOCK_FRAMES * NUM_CHANNELS];

// ============================================================================
// UI tones
// ============================================================================

#if ENABLE_UI_SOUNDS

typedef struct {
  uint16_t freq; // 0 = rest
  uint16_t duration_ms;
} ui_tone_t;

static const ui_tone_t sound_powerup[] = {{330, 100}, {392, 100}, {659, 100},
                                          {523, 100}, {587, 100}, {784, 300},
                                          {0, 0}};
static const ui_tone_t sound_connect[] = {{987, 100}, {1318, 300}, {0, 0}};
static const ui_tone_t sound_disconnect[] = {
    {330, 150}, {261, 150}, {196, 300}, {0, 0}};
static const ui_tone_t sound_forget[] = {{523, 80}, {0, 60},    {523, 80},
                                         {0, 60},   {262, 400}, {0, 0}};

static const ui_tone_t *const ui_sounds[UI_SOUND_COUNT] = {
    [UI_SOUND_POWERUP] = sound_powerup,
    [UI_SOUND_CONNECT] = sound_connect,
    [UI_SOUND_DISCONNECT] = sound_disconnect,
    [UI_SOUND_FORGET] = sound_forget,
};

static const ui_tone_t *tone_note;
static uint32_t tone_samples_left;
static uint32_t tone_phase, tone_phase_inc;

static void tone_load_note(void) {
  if (tone_note->duration_ms == 0) {
    tone_note = NULL;
    return;
  }
  const uint32_t rate = i2s_output_get_sample_rate();
  tone_samples_left = rate * tone_note->duration_ms / 1000;
  if (tone_samples_left == 0) tone_samples_left = 1;
  tone_phase_inc = (uint32_t)(((uint64_t)tone_note->freq << 32) / rate);
}

static void tone_start(const ui_tone_t *sequence) {
  tone_note = sequence;
  tone_phase = 0;
  tone_load_note();
}

static inline bool tone_active(void) {
  return tone_note != NULL;
}

static void tone_mix(int16_t *buf, uint32_t frames) {
  for (uint32_t i = 0; i < frames && tone_note; i++) {
    if (tone_note->freq) {
      const int32_t v =
          (tone_phase < 0x80000000u) ? UI_SOUND_VOLUME : -UI_SOUND_VOLUME;
      buf[2 * i] = saturate_s16(buf[2 * i] + v);
      buf[2 * i + 1] = saturate_s16(buf[2 * i + 1] + v);
      tone_phase += tone_phase_inc;
    }
    if (--tone_samples_left == 0) {
      tone_note++;
      tone_load_note();
    }
  }
}

#else

static inline bool tone_active(void) {
  return false;
}
static inline void tone_mix(int16_t *buf, uint32_t frames) {
  (void)buf;
  (void)frames;
}

#endif

// ============================================================================
// Output
// ============================================================================

static inline uint32_t music_gain(void) {
  return soft_muted ? 0 : volume_to_gain_q16(target_volume);
}

// Gain ramps linearly across the block so volume steps and fades don't click.
// Polling take_audio_buffer() paces core 1 to the DAC clock while avoiding
// RP2350 software-spinlock + WFE contention with Core 0's I2S DMA IRQ.
static void output_block(const int16_t *pcm, uint32_t frames,
                         uint32_t target_gain) {
  if (frames == 0) return;

  audio_buffer_t *buf = NULL;
  while ((buf = take_audio_buffer(pool, false)) == NULL) {
    heartbeat++;
    busy_wait_us_32(250);
  }
  if (frames > buf->max_sample_count) frames = buf->max_sample_count;
  int16_t *out = (int16_t *)buf->buffer->bytes;

  if (target_gain == current_gain_q16) {
    for (uint32_t i = 0; i < frames * NUM_CHANNELS; i++) {
      out[i] = apply_gain_q16(pcm[i], target_gain);
    }
  } else {
    int32_t gain = (int32_t)current_gain_q16;
    const int32_t step =
        ((int32_t)target_gain - (int32_t)current_gain_q16) / (int32_t)frames;
    for (uint32_t f = 0; f < frames; f++) {
      gain += step;
      out[2 * f] = apply_gain_q16(pcm[2 * f], (uint32_t)gain);
      out[2 * f + 1] = apply_gain_q16(pcm[2 * f + 1], (uint32_t)gain);
    }
    current_gain_q16 = target_gain;
  }

  tone_mix(out, frames);

  buf->sample_count = frames;
  give_audio_buffer(pool, buf);
}

static void handle_pcm_data(int16_t *data, int num_frames, int num_channels,
                            int sample_rate, void *context) {
  (void)context;
  if (num_frames <= 0 || num_frames > SBC_MAX_PCM_FRAMES) return;
  if (num_channels != 1 && num_channels != 2) return;

  if ((uint32_t)sample_rate != i2s_output_get_sample_rate()) {
    i2s_output_set_sample_rate((uint32_t)sample_rate);
  }

  const int16_t *stereo = data;
  if (num_channels == 1) {
    for (int i = 0; i < num_frames; i++) {
      upmix_buffer[2 * i] = data[i];
      upmix_buffer[2 * i + 1] = data[i];
    }
    stereo = upmix_buffer;
  }

  const uint32_t frames = btstack_resample_block(
      &resampler, stereo, (uint32_t)num_frames, resample_buffer);

  output_block(resample_buffer, frames, fade_out_this_frame ? 0 : music_gain());
  last_frame_pcm_samples = (uint32_t)num_frames;
}

// ============================================================================
// Decoder
// ============================================================================

static void decoder_reset(void) {
  // BTstack's init_instance() only clears sizeof(encoder) bytes of this
  // (larger) struct, so clear it fully.
  memset(&sbc_decoder_context, 0, sizeof(sbc_decoder_context));
  sbc_decoder =
      btstack_sbc_decoder_bluedroid_init_instance(&sbc_decoder_context);
  sbc_decoder->configure(&sbc_decoder_context, SBC_MODE_STANDARD,
                         &handle_pcm_data, NULL);
  btstack_resample_init(&resampler, NUM_CHANNELS);
  fade_out_this_frame = false;
  current_gain_q16 = 0;
}

static void discard_stale_frames(uint8_t gen) {
  while (queue_try_peek(&sbc_queue, &core1_frame) && core1_frame.gen != gen) {
    queue_try_remove(&sbc_queue, &core1_frame);
  }
}

#if ENABLE_LATENCY_LOGGING
static uint32_t buffered_latency_ms(uint32_t queued_frames) {
  const uint32_t samples =
      (queued_frames + I2S_BUFFER_COUNT) * last_frame_pcm_samples +
      I2S_CONSUMER_SAMPLES;
  return samples * 1000 / i2s_output_get_sample_rate();
}
#endif

static void decode_one_frame(uint32_t level, uint8_t gen) {
  uint32_t factor = 0x10000;
  if (level < OPTIMAL_FRAMES_MIN) {
    factor -= RESAMPLE_NUDGE;
  } else if (level > OPTIMAL_FRAMES_MAX) {
    factor += RESAMPLE_NUDGE;
  }
  btstack_resample_set_factor(&resampler, factor);

  if (!queue_try_remove(&sbc_queue, &core1_frame)) return;
  if (core1_frame.gen != gen) return;

  // Last frame before an underrun: fade it out instead of cutting off.
  fade_out_this_frame = queue_is_empty(&sbc_queue);

#if ENABLE_LATENCY_LOGGING
  static uint32_t log_counter;
  if (++log_counter >= 150) {
    log_counter = 0;
    printf("[audio] latency ~%lu ms (queue %lu) | underruns %lu | dropped "
           "%lu\n",
           (unsigned long)buffered_latency_ms(level), (unsigned long)level,
           (unsigned long)underruns, (unsigned long)dropped_frames);
  }
#endif

  sbc_decoder->decode_signed_16(&sbc_decoder_context, 0, core1_frame.data,
                                core1_frame.length);
}

void audio_engine_core1_main(void) {
  // Core 1 is launched by main, not from BTstack's asynchronous callback.
  // Do not touch flash, alarms, or the I2S pool until Classic Bluetooth is
  // fully working; those shared services are being initialized on Core 0.
  startup_state = AUDIO_ENGINE_STARTUP_WAITING_FOR_BT;
  while (!start_requested) {
    tight_loop_contents();
  }
  __mem_fence_acquire();
  printf("[audio] Core 1 activating\n");
  startup_state = AUDIO_ENGINE_STARTUP_INITIALIZING;
  if (!flash_safe_execute_core_init()) {
    startup_state = AUDIO_ENGINE_STARTUP_FLASH_LOCKOUT_FAILED;
    while (true) {
      tight_loop_contents();
    }
  }

  pool = i2s_output_get_producer_pool();
  if (!pool) {
    startup_state = AUDIO_ENGINE_STARTUP_NO_I2S_POOL;
    while (true) {
      tight_loop_contents();
    }
  }

  uint8_t gen = stream_gen;
  // Start at zero so a request made immediately after Core 1 is launched is
  // not mistaken for the baseline state and silently lost.
  uint32_t sound_seq_seen = 0;
  bool playing = false;
  decoder_reset();
  startup_state = AUDIO_ENGINE_STARTUP_READY;
  printf("[audio] Core 1 ready\n");

  while (true) {
    heartbeat++;

#if ENABLE_UI_SOUNDS
    const uint32_t seq = sound_request_seq;
    if (seq != sound_seq_seen) {
      sound_seq_seen = seq;
      __mem_fence_acquire();
      tone_start(ui_sounds[sound_request]);
    }
#endif

    const uint8_t wanted_gen = stream_gen;
    if (wanted_gen != gen) {
      gen = wanted_gen;
      playing = false;
      discard_stale_frames(gen);
      decoder_reset();
    }

    const uint32_t level = queue_get_level(&sbc_queue);
    if (playing && level == 0) {
      playing = false;
      underruns++;
      printf("[audio] Underrun #%lu, rebuffering (dropped frames: %lu)\n",
             (unsigned long)underruns, (unsigned long)dropped_frames);
    } else if (!playing && level >= OPTIMAL_FRAMES_MIN) {
      playing = true;
      current_gain_q16 = 0; // fade in
    }

    if (playing) {
      decode_one_frame(level, gen);
    } else if (tone_active()) {
      output_block(silence, TONE_BLOCK_FRAMES, current_gain_q16);
    } else {
      // Core 0 owns the default alarm pool used by CYW43/BTstack. Do not use
      // sleep_ms() on Core 1: it can schedule against that shared pool and
      // prevent the Bluetooth run loop's timers from being serviced.
      busy_wait_us_32(1000);
    }
  }
}

// ============================================================================
// Core 0 API
// ============================================================================

bool audio_engine_init(void) {
  queue_init(&sbc_queue, sizeof(sbc_frame_t), QUEUE_CAPACITY_FRAMES);
  return true;
}

bool audio_engine_launch_core1(void) {
  if (core1_started || startup_state != AUDIO_ENGINE_STARTUP_NOT_STARTED) {
    return false;
  }
  core1_started = true;
  multicore_launch_core1(audio_engine_core1_main);
  return true;
}

bool audio_engine_start(void) {
  if (!core1_started || startup_state != AUDIO_ENGINE_STARTUP_WAITING_FOR_BT) {
    return false;
  }
  start_requested = true;
  __mem_fence_release();
  return true;
}

void audio_engine_begin_stream(void) {
  stream_gen++;
}

void audio_engine_end_stream(void) {
  stream_gen++;
}

bool audio_engine_push_sbc_frame(const uint8_t *frame, uint16_t length) {
  static sbc_frame_t slot; // core 0 is single-threaded; keeps it off the stack
  static bool was_dropping;

  if (length == 0 || length > SBC_MAX_FRAME_SIZE) return false;

  slot.gen = stream_gen;
  slot.length = (uint8_t)length;
  memcpy(slot.data, frame, length);

  if (queue_try_add(&sbc_queue, &slot)) {
    was_dropping = false;
    return true;
  }

  dropped_frames++;
  if (!was_dropping) {
    printf("[audio] SBC queue full, dropping frames\n");
    was_dropping = true;
  }
  return false;
}

void audio_engine_set_volume(uint8_t avrcp_volume) {
  target_volume = avrcp_volume > 127 ? 127 : avrcp_volume;
}

void audio_engine_set_mute(bool muted) {
  soft_muted = muted;
}

void audio_engine_play_sound(ui_sound_t sound) {
#if ENABLE_UI_SOUNDS
  if (sound >= UI_SOUND_COUNT) return;
  sound_request = (uint8_t)sound;
  __mem_fence_release();
  sound_request_seq++;
#else
  (void)sound;
#endif
}

uint32_t audio_engine_heartbeat(void) {
  return heartbeat;
}

audio_engine_startup_state_t audio_engine_get_startup_state(void) {
  return startup_state;
}

uint16_t audio_engine_nominal_latency_ms(void) {
  const uint32_t frames =
      (OPTIMAL_FRAMES_MIN + OPTIMAL_FRAMES_MAX) / 2 + I2S_BUFFER_COUNT;
  return (uint16_t)((frames * SBC_MAX_PCM_FRAMES + I2S_CONSUMER_SAMPLES) *
                    1000 / I2S_SAMPLE_RATE);
}
