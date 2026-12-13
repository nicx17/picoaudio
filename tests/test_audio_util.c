#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio_util.h"

static uint8_t make_sbc_cfg(uint8_t freq, uint8_t blocks_idx, uint8_t mode,
                            uint8_t alloc, uint8_t subbands_idx) {
  return (uint8_t)(((freq & 3u) << 6) | ((blocks_idx & 3u) << 4) |
                   ((mode & 3u) << 2) | ((alloc & 1u) << 1) |
                   (subbands_idx & 1u));
}

static void test_sbc_frame_length(void) {
  uint8_t f[4] = {0x9C, 0, 53, 0};

  // Too short or bad syncword / bitpool.
  assert(sbc_frame_length(f, 0) == 0);
  assert(sbc_frame_length(f, 3) == 0);
  f[0] = 0x00;
  assert(sbc_frame_length(f, 100) == 0);
  f[0] = SBC_SYNCWORD;
  f[2] = 0;
  assert(sbc_frame_length(f, 100) == 0);
  f[2] = 1;
  assert(sbc_frame_length(f, 100) == 0);

  // Mono, 4 blocks (0), 4 subbands (0), bitpool 2: 4 + 2 + ceil(8/8) = 7.
  f[1] = make_sbc_cfg(2, 0, 0, 0, 0);
  f[2] = 2;
  assert(sbc_frame_length(f, 6) == 0);
  assert(sbc_frame_length(f, 7) == 7);
  assert(sbc_frame_length(f, 100) == 7);

  // Joint stereo, 16 blocks (3), 8 subbands (1), bitpool 53: 119 bytes.
  f[1] = make_sbc_cfg(2, 3, 3, 0, 1);
  f[2] = 53;
  assert(sbc_frame_length(f, 118) == 0);
  assert(sbc_frame_length(f, 119) == 119);

  // Stereo, 16 blocks, 8 subbands, bitpool 53: 118 bytes.
  f[1] = make_sbc_cfg(2, 3, 2, 0, 1);
  assert(sbc_frame_length(f, 118) == 118);

  // Dual channel worst case: 16 blocks, 8 subbands, bitpool 53: 224 bytes.
  f[1] = make_sbc_cfg(2, 3, 1, 0, 1);
  assert(sbc_frame_length(f, 223) == 0);
  assert(sbc_frame_length(f, 224) == SBC_MAX_FRAME_SIZE);

  // Odd rounding: Stereo, 12 blocks (2), 4 subbands (0), bitpool 15:
  // 4 + 4 + ceil(180/8) = 8 + 23 = 31.
  f[1] = make_sbc_cfg(3, 2, 2, 1, 0);
  f[2] = 15;
  assert(sbc_frame_length(f, 31) == 31);
}

static void test_a2dp_parse_sbc_payload(void) {
  uint8_t pkt[64];
  a2dp_sbc_payload_t out;

  memset(pkt, 0, sizeof(pkt));
  assert(a2dp_parse_sbc_payload(pkt, 12, &out) == -1);
  assert(a2dp_parse_sbc_payload(pkt, 0x10000u, &out) == -1);

  // Wrong RTP version.
  pkt[0] = 0x40;
  pkt[12] = 0x01;
  assert(a2dp_parse_sbc_payload(pkt, 20, &out) == -1);

  // Basic RTP v2 with 3 SBC frames.
  pkt[0] = 0x80;
  pkt[12] = 0x03;
  assert(a2dp_parse_sbc_payload(pkt, 20, &out) == 0);
  assert(out.offset == 13);
  assert(out.end == 20);
  assert(out.num_frames == 3);

  // Fragmented SBC frames or 0 frames are rejected.
  pkt[12] = 0x81;
  assert(a2dp_parse_sbc_payload(pkt, 20, &out) == -1);
  pkt[12] = 0x00;
  assert(a2dp_parse_sbc_payload(pkt, 20, &out) == -1);

  // CSRC (2) + extension (1 word = 4 bytes payload + 4 bytes ext hdr) + pad
  // (4).
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x80 | 0x20 | 0x10 | 0x02; // V=2, P=1, X=1, CC=2
  // pos after CSRC = 12 + 8 = 20; ext len = 1 -> ext ends at 28
  pkt[22] = 0x00;
  pkt[23] = 0x01;
  pkt[28] = 0x02; // 2 SBC frames
  pkt[49] = 4;    // 4 padding bytes at end of 50-byte packet
  assert(a2dp_parse_sbc_payload(pkt, 50, &out) == 0);
  assert(out.offset == 29);
  assert(out.end == 46);
  assert(out.num_frames == 2);

  // Invalid padding (0 or exceeding remaining payload).
  pkt[49] = 0;
  assert(a2dp_parse_sbc_payload(pkt, 50, &out) == -1);
  pkt[49] = 23; // 50 - 28 = 22 bytes after CSRC+ext, so pad 23 is invalid
  assert(a2dp_parse_sbc_payload(pkt, 50, &out) == -1);
  pkt[49] = 22; // leaves 0 bytes for SBC header
  assert(a2dp_parse_sbc_payload(pkt, 50, &out) == -1);

  // Truncated extension header.
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x90;
  assert(a2dp_parse_sbc_payload(pkt, 15, &out) == -1);
}

static void test_volume_and_saturation(void) {
  assert(volume_to_gain_q16(0) == 0);
  uint32_t prev = 0;
  for (uint8_t v = 1; v <= 127; v++) {
    uint32_t g = volume_to_gain_q16(v);
    assert(g >= prev);
    assert(g < 65536u);
    prev = g;
  }
  assert(volume_to_gain_q16(200) == volume_to_gain_q16(127));

  uint32_t max_gain = volume_to_gain_q16(127);
  assert(apply_gain_q16(32767, 0) == 0);
  assert(apply_gain_q16(-32768, 0) == 0);
  assert(apply_gain_q16(32767, max_gain) > 30000);
  assert(apply_gain_q16(-32768, max_gain) < -30000);

  assert(saturate_s16(0) == 0);
  assert(saturate_s16(32767) == 32767);
  assert(saturate_s16(50000) == 32767);
  assert(saturate_s16(-32768) == -32768);
  assert(saturate_s16(-50000) == -32768);
}

int main(void) {
  test_sbc_frame_length();
  test_a2dp_parse_sbc_payload();
  test_volume_and_saturation();
  printf("All audio_util tests passed.\n");
  return 0;
}
