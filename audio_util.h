// Pure helpers (no SDK deps) so they can be unit-tested on the host.
// Media packets are untrusted remote input: every length is bounds-checked.

#ifndef AUDIO_UTIL_H
#define AUDIO_UTIL_H

#include <stdint.h>

#define SBC_SYNCWORD    0x9C
#define SBC_HEADER_SIZE 4

// Worst case for max bitpool 53: dual channel, 16 blocks, 8 subbands.
#define SBC_MAX_FRAME_SIZE 224
#define SBC_MAX_PCM_FRAMES 128

// Returns the SBC frame length, or 0 if invalid or longer than `available`.
static inline uint16_t sbc_frame_length(const uint8_t *frame,
                                        uint32_t available) {
  if (available < SBC_HEADER_SIZE || frame[0] != SBC_SYNCWORD) return 0;

  const uint8_t cfg = frame[1];
  const uint32_t bitpool = frame[2];
  if (bitpool < 2) return 0;

  const uint32_t blocks = 4u * (((cfg >> 4) & 0x03u) + 1u);
  const uint32_t mode = (cfg >> 2) & 0x03u; // 0 mono 1 dual 2 stereo 3 joint
  const uint32_t subbands = (cfg & 0x01u) ? 8u : 4u;
  const uint32_t channels = (mode == 0) ? 1u : 2u;

  uint32_t audio_bits;
  if (mode <= 1) {
    audio_bits = blocks * channels * bitpool;
  } else if (mode == 2) {
    audio_bits = blocks * bitpool;
  } else {
    audio_bits = subbands + blocks * bitpool;
  }

  const uint32_t length = SBC_HEADER_SIZE + (4u * subbands * channels) / 8u +
                          (audio_bits + 7u) / 8u;
  return length > available ? 0 : (uint16_t)length;
}

#define RTP_FIXED_HEADER_SIZE 12

typedef struct {
  uint16_t offset; // first SBC frame
  uint16_t end;    // end of SBC payload (padding removed)
  uint8_t num_frames;
} a2dp_sbc_payload_t;

// Returns 0 on success, -1 if malformed, empty or fragmented.
static inline int a2dp_parse_sbc_payload(const uint8_t *packet, uint32_t size,
                                         a2dp_sbc_payload_t *out) {
  if (size < RTP_FIXED_HEADER_SIZE + 1 || size > 0xFFFFu) return -1;

  const uint8_t b0 = packet[0];
  if ((b0 >> 6) != 2) return -1;

  uint32_t pos = RTP_FIXED_HEADER_SIZE + 4u * (b0 & 0x0Fu); // CSRC list
  if (b0 & 0x10u) {                                         // extension
    if (pos + 4 > size) return -1;
    pos += 4 + 4u * (((uint32_t)packet[pos + 2] << 8) | packet[pos + 3]);
  }
  if (pos >= size) return -1;

  uint32_t end = size;
  if (b0 & 0x20u) { // padding
    const uint32_t pad = packet[size - 1];
    if (pad == 0 || pad > end - pos) return -1;
    end -= pad;
  }
  if (pos + 1 > end) return -1;

  const uint8_t sbc_header = packet[pos++];
  if (sbc_header & 0x80u) return -1;
  const uint8_t num_frames = sbc_header & 0x0Fu;
  if (num_frames == 0) return -1;

  out->offset = (uint16_t)pos;
  out->end = (uint16_t)end;
  out->num_frames = num_frames;
  return 0;
}

// 127^2 = 16129 would be unity; 17000 leaves ~0.45 dB headroom.
#define VOLUME_HEADROOM_DIVISOR 17000u

// Squared taper. Result is always < 65536, so applying it can't overflow.
static inline uint32_t volume_to_gain_q16(uint8_t volume) {
  if (volume > 127) volume = 127;
  return ((uint32_t)volume * volume * 65536u) / VOLUME_HEADROOM_DIVISOR;
}

static inline int16_t apply_gain_q16(int16_t sample, uint32_t gain_q16) {
  return (int16_t)(((int32_t)sample * (int32_t)gain_q16) >> 16);
}

static inline int16_t saturate_s16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}

#endif // AUDIO_UTIL_H
