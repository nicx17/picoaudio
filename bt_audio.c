/*
 * bt_audio.c - Bluetooth A2DP Sink + AVRCP Controller/Target
 *
 * Runs on core 0 in the BTstack run loop. Tracks connections, picks the
 * audible stream and forwards its SBC frames to the audio engine (core 1).
 *
 * Based on BTstack's a2dp_sink_demo.c by BlueKitchen GmbH.
 */

#include "bt_audio.h"
#include "audio_engine.h"
#include "audio_util.h"
#include "i2s_output.h"
#include "led_status.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "app_config.h"
#include "btstack.h"
#include "btstack_tlv.h"

avctp_packet_type_t __real_avctp_get_packet_type(avrcp_connection_t *connection,
                                                 uint16_t *max_payload_size);

/*
 * BTstack's avctp_get_packet_type() returns AVCTP_SINGLE_PACKET without
 * assigning *max_payload_size when l2cap_mtu >=
 * AVRCP_MAX_AV_C_MESSAGE_FRAME_SIZE, leaving callers in avrcp_target.c /
 * avrcp_controller.c reading uninitialized stack memory to clamp bytes_to_copy.
 * Pre-initialize it to the effective frame limit so single-packet AV/C frames
 * are never truncated.
 */
avctp_packet_type_t __wrap_avctp_get_packet_type(avrcp_connection_t *connection,
                                                 uint16_t *max_payload_size) {
  if (max_payload_size != NULL && connection != NULL) {
    *max_payload_size =
        btstack_min(connection->l2cap_mtu, AVRCP_MAX_AV_C_MESSAGE_FRAME_SIZE);
  }
  return __real_avctp_get_packet_type(connection, max_payload_size);
}

#ifndef BT_DEVICE_NAME
#define BT_DEVICE_NAME "Pico2W-Audio"
#endif

#define VOLUME_STEP            8
#define AVRCP_CONNECT_DELAY_MS 2000
#define TLV_TAG_LAST_DEVICE    0x4C415354 // 'LAST'

_Static_assert(BT_SBC_MAX_BITPOOL >= 2 && BT_SBC_MAX_BITPOOL <= 53,
               "SBC_MAX_FRAME_SIZE assumes bitpool <= 53");

// 44.1 + 48 kHz (both mandatory for sinks), all channel modes, block
// lengths, subbands and allocation methods.
static uint8_t media_sbc_codec_capabilities[] = {0x3F, 0xFF, 2,
                                                 BT_SBC_MAX_BITPOOL};

static uint8_t sdp_avdtp_sink_service_buffer[150];
static uint8_t sdp_avrcp_target_service_buffer[150];
static uint8_t sdp_avrcp_controller_service_buffer[200];
static uint8_t device_id_sdp_service_buffer[100];

typedef enum {
  STREAM_STATE_CLOSED,
  STREAM_STATE_OPEN,
  STREAM_STATE_PLAYING,
  STREAM_STATE_PAUSED,
} stream_state_t;

typedef struct {
  bd_addr_t addr;
  hci_con_handle_t con_handle;
  uint16_t a2dp_cid;
  uint8_t local_seid;
  stream_state_t stream_state;
  bool delay_reported;
} a2dp_connection_t;

typedef struct {
  bd_addr_t addr;
  hci_con_handle_t con_handle;
  uint16_t avrcp_cid;
  uint16_t supported_notifications;
  bool playing;
  bool playback_status_known;
  bool abs_volume; // phone uses SetAbsoluteVolume, so we apply the gain
  uint8_t volume;
} bt_avrcp_state_t;

static uint8_t sbc_codec_configuration[MAX_CONNECTIONS][4];
static a2dp_connection_t a2dp_connections[MAX_CONNECTIONS];
static bt_avrcp_state_t avrcp_connections[MAX_CONNECTIONS];
static uint16_t active_a2dp_cid;
static uint16_t last_active_a2dp_cid;
static uint8_t active_seid;
static bool hardware_muted;

static btstack_packet_callback_registration_t hci_event_callback_registration;

// ============================================================================
// Connection lookup
// ============================================================================

static a2dp_connection_t *get_a2dp_connection(uint16_t cid) {
  if (cid == 0) return NULL;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid == cid) return &a2dp_connections[i];
  }
  return NULL;
}

static a2dp_connection_t *get_free_a2dp_connection(void) {
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid == 0) return &a2dp_connections[i];
  }
  return NULL;
}

static int count_a2dp_connections(void) {
  int count = 0;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid != 0) count++;
  }
  return count;
}

static bt_avrcp_state_t *get_avrcp_connection(uint16_t cid) {
  if (cid == 0) return NULL;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (avrcp_connections[i].avrcp_cid == cid) return &avrcp_connections[i];
  }
  return NULL;
}

static bt_avrcp_state_t *get_free_avrcp_connection(void) {
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (avrcp_connections[i].avrcp_cid == 0) return &avrcp_connections[i];
  }
  return NULL;
}

static bt_avrcp_state_t *get_avrcp_for_addr(const bd_addr_t addr) {
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (avrcp_connections[i].avrcp_cid != 0 &&
        bd_addr_cmp(avrcp_connections[i].addr, addr) == 0) {
      return &avrcp_connections[i];
    }
  }
  return NULL;
}

// ============================================================================
// Active stream, volume, LED, discoverability
// ============================================================================

// Phones without absolute volume scale the audio themselves: play at full.
static void sync_engine_volume(void) {
  static uint8_t last_synced_volume = 0xFF;
  uint8_t volume = 127;
  a2dp_connection_t *a2dp = get_a2dp_connection(active_a2dp_cid);
  if (a2dp) {
    bt_avrcp_state_t *avrcp = get_avrcp_for_addr(a2dp->addr);
    if (avrcp) volume = avrcp->volume;
  }
  if (volume != last_synced_volume) {
    last_synced_volume = volume;
    printf("[bt] Audio engine volume -> %u/127\n", volume);
  }
  audio_engine_set_volume(volume);
}

static void update_led(void) {
  if (active_a2dp_cid != 0) {
    led_status_set(LED_STATE_STREAMING);
  } else if (count_a2dp_connections() > 0) {
    led_status_set(LED_STATE_CONNECTED);
  } else {
    led_status_set(LED_STATE_DISCOVERABLE);
  }
}

static void update_discoverability(void) {
  const bool full = count_a2dp_connections() >= MAX_CONNECTIONS;
  printf("[bt] Discoverability %s\n", full ? "OFF (slots full)" : "ON");
  gap_discoverable_control(full ? 0 : 1);
  update_led();
}

static void set_active_stream(a2dp_connection_t *conn) {
  if (conn) {
    active_a2dp_cid = conn->a2dp_cid;
    last_active_a2dp_cid = conn->a2dp_cid;
    active_seid = conn->local_seid;
    audio_engine_begin_stream();
    printf("[bt] Active stream: cid 0x%04x\n", active_a2dp_cid);
  } else {
    active_a2dp_cid = 0;
    active_seid = 0;
    audio_engine_end_stream();
  }
  sync_engine_volume();
  update_led();
}

// Active stream stopped: fall back to another device that is still playing.
static void switch_active_stream(void) {
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid != 0 &&
        a2dp_connections[i].stream_state == STREAM_STATE_PLAYING) {
      set_active_stream(&a2dp_connections[i]);
      return;
    }
  }
  set_active_stream(NULL);
}

static void send_delay_report(a2dp_connection_t *conn) {
#if ENABLE_DELAY_REPORTING
  if (conn->delay_reported || conn->local_seid == 0) return;
  const uint16_t delay_100us = audio_engine_nominal_latency_ms() * 10;
  conn->delay_reported =
      avdtp_sink_delay_report(conn->a2dp_cid, conn->local_seid, delay_100us) ==
      ERROR_CODE_SUCCESS;
#else
  (void)conn;
#endif
}

// ============================================================================
// Last device persistence + auto-reconnect
// ============================================================================

static bool load_last_device(bd_addr_t addr) {
  const btstack_tlv_t *tlv;
  void *ctx;
  btstack_tlv_get_instance(&tlv, &ctx);
  if (!tlv) return false;
  return tlv->get_tag(ctx, TLV_TAG_LAST_DEVICE, addr, BD_ADDR_LEN) ==
         BD_ADDR_LEN;
}

static void remember_last_device(const bd_addr_t addr) {
  bd_addr_t stored;
  if (load_last_device(stored) && bd_addr_cmp(stored, addr) == 0) return;

  const btstack_tlv_t *tlv;
  void *ctx;
  btstack_tlv_get_instance(&tlv, &ctx);
  if (tlv) tlv->store_tag(ctx, TLV_TAG_LAST_DEVICE, addr, BD_ADDR_LEN);
}

static void forget_last_device(void) {
  const btstack_tlv_t *tlv;
  void *ctx;
  btstack_tlv_get_instance(&tlv, &ctx);
  if (tlv) tlv->delete_tag(ctx, TLV_TAG_LAST_DEVICE);
}

static btstack_timer_source_t avrcp_connect_timer;

// Phones usually open AVRCP alongside A2DP; open it ourselves if they don't.
static void avrcp_connect_if_missing(btstack_timer_source_t *ts) {
  (void)ts;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid != 0 &&
        !get_avrcp_for_addr(a2dp_connections[i].addr)) {
      uint16_t cid = 0;
      const uint8_t status = avrcp_connect(a2dp_connections[i].addr, &cid);
      printf("[avrcp] Opening AVRCP to %s (status 0x%02x)\n",
             bd_addr_to_str(a2dp_connections[i].addr), status);
      return;
    }
  }
}

static void avrcp_connect_schedule(void) {
  btstack_run_loop_remove_timer(&avrcp_connect_timer);
  btstack_run_loop_set_timer_handler(&avrcp_connect_timer,
                                     avrcp_connect_if_missing);
  btstack_run_loop_set_timer(&avrcp_connect_timer, AVRCP_CONNECT_DELAY_MS);
  btstack_run_loop_add_timer(&avrcp_connect_timer);
}

static void avrcp_connect_cancel(void) {
  btstack_run_loop_remove_timer(&avrcp_connect_timer);
}

#if AUTO_RECONNECT_ATTEMPTS > 0

static btstack_timer_source_t reconnect_timer;
static bd_addr_t reconnect_addr;
static uint8_t reconnect_attempts_left;
static uint16_t reconnect_cid;

static void reconnect_attempt(btstack_timer_source_t *ts);

static void reconnect_schedule(void) {
  if (reconnect_attempts_left == 0) return;
  btstack_run_loop_remove_timer(&reconnect_timer);
  btstack_run_loop_set_timer_handler(&reconnect_timer, reconnect_attempt);
  btstack_run_loop_set_timer(&reconnect_timer, AUTO_RECONNECT_RETRY_MS);
  btstack_run_loop_add_timer(&reconnect_timer);
}

static void reconnect_attempt(btstack_timer_source_t *ts) {
  (void)ts;
  if (reconnect_attempts_left == 0 || count_a2dp_connections() > 0) {
    reconnect_attempts_left = 0;
    return;
  }
  reconnect_attempts_left--;
  printf("[bt] Reconnecting to %s (%u retries left)\n",
         bd_addr_to_str(reconnect_addr), reconnect_attempts_left);
  if (a2dp_sink_establish_stream(reconnect_addr, &reconnect_cid) !=
      ERROR_CODE_SUCCESS) {
    reconnect_cid = 0;
    reconnect_schedule();
  }
}

static void reconnect_start(void) {
  if (!load_last_device(reconnect_addr)) return;
  reconnect_attempts_left = AUTO_RECONNECT_ATTEMPTS;
  reconnect_attempt(NULL);
}

static void reconnect_stop(void) {
  reconnect_attempts_left = 0;
  btstack_run_loop_remove_timer(&reconnect_timer);
}

#else

static void reconnect_start(void) {}
static void reconnect_stop(void) {}

#endif

// ============================================================================
// Media packets (SBC frames arrive here)
// ============================================================================

static void handle_l2cap_media_data_packet(uint8_t seid, uint8_t *packet,
                                           uint16_t size) {
  if (active_seid == 0 || seid != active_seid) return;

  a2dp_sbc_payload_t payload;
  if (a2dp_parse_sbc_payload(packet, size, &payload) != 0) return;

  uint32_t pos = payload.offset;
  for (uint8_t i = 0; i < payload.num_frames; i++) {
    const uint16_t len = sbc_frame_length(packet + pos, payload.end - pos);
    if (len == 0 || len > SBC_MAX_FRAME_SIZE) return;
    audio_engine_push_sbc_frame(packet + pos, len);
    pos += len;
  }
}

// ============================================================================
// A2DP events
// ============================================================================

static void a2dp_sink_packet_handler(uint8_t packet_type, uint16_t channel,
                                     uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;

  if (packet_type != HCI_EVENT_PACKET) return;
  if (hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META) return;

  switch (hci_event_a2dp_meta_get_subevent_code(packet)) {
  case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED: {
    const uint8_t status =
        a2dp_subevent_signaling_connection_established_get_status(packet);
    const uint16_t cid =
        a2dp_subevent_signaling_connection_established_get_a2dp_cid(packet);

    if (status != ERROR_CODE_SUCCESS) {
      printf("[bt] A2DP connection FAILED: status 0x%02x\n", status);
#if AUTO_RECONNECT_ATTEMPTS > 0
      if (reconnect_cid != 0 && cid == reconnect_cid) {
        reconnect_cid = 0;
        reconnect_schedule();
      }
#endif
      return;
    }

    a2dp_connection_t *conn = get_free_a2dp_connection();
    if (!conn) {
      printf("[bt] No free A2DP slot, rejecting cid 0x%04x\n", cid);
      a2dp_sink_disconnect(cid);
      return;
    }

    memset(conn, 0, sizeof(*conn));
    conn->a2dp_cid = cid;
    conn->con_handle =
        a2dp_subevent_signaling_connection_established_get_con_handle(packet);
    a2dp_subevent_signaling_connection_established_get_bd_addr(packet,
                                                               conn->addr);
    printf("[bt] A2DP connected: cid 0x%04x, addr %s\n", cid,
           bd_addr_to_str(conn->addr));

    remember_last_device(conn->addr);
#if AUTO_RECONNECT_ATTEMPTS > 0
    reconnect_cid = 0;
#endif
    reconnect_stop();
    avrcp_connect_schedule();

    update_discoverability();
    audio_engine_play_sound(UI_SOUND_CONNECT);
    break;
  }

  case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION:
    printf(
        "[bt] SBC config: %u Hz, %u ch, bitpool %u-%u\n",
        a2dp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(
            packet),
        a2dp_subevent_signaling_media_codec_sbc_configuration_get_num_channels(
            packet),
        a2dp_subevent_signaling_media_codec_sbc_configuration_get_min_bitpool_value(
            packet),
        a2dp_subevent_signaling_media_codec_sbc_configuration_get_max_bitpool_value(
            packet));
    break;

  case A2DP_SUBEVENT_STREAM_ESTABLISHED: {
    const uint8_t status = a2dp_subevent_stream_established_get_status(packet);
    if (status != ERROR_CODE_SUCCESS) {
      printf("[bt] Stream setup FAILED: status 0x%02x\n", status);
      return;
    }
    a2dp_connection_t *conn = get_a2dp_connection(
        a2dp_subevent_stream_established_get_a2dp_cid(packet));
    if (!conn) return;

    conn->stream_state = STREAM_STATE_OPEN;
    conn->local_seid = a2dp_subevent_stream_established_get_local_seid(packet);
    conn->delay_reported = false;
    printf("[bt] A2DP stream established, seid %u\n", conn->local_seid);
    send_delay_report(conn);
    break;
  }

  case A2DP_SUBEVENT_STREAM_STARTED: {
    const uint16_t cid = a2dp_subevent_stream_started_get_a2dp_cid(packet);
    a2dp_connection_t *conn = get_a2dp_connection(cid);
    if (!conn) break;

    printf("[bt] Stream STARTED for cid 0x%04x\n", cid);
    conn->stream_state = STREAM_STATE_PLAYING;
    send_delay_report(conn); // retry if refused earlier
    if (active_a2dp_cid == 0) set_active_stream(conn);
    break;
  }

  case A2DP_SUBEVENT_STREAM_SUSPENDED:
  case A2DP_SUBEVENT_STREAM_STOPPED:
  case A2DP_SUBEVENT_STREAM_RELEASED: {
    // All three events share the same layout for the cid field.
    const uint16_t cid = a2dp_subevent_stream_suspended_get_a2dp_cid(packet);
    a2dp_connection_t *conn = get_a2dp_connection(cid);
    if (!conn) break;

    printf("[bt] Stream paused/stopped for cid 0x%04x\n", cid);
    if (hci_event_a2dp_meta_get_subevent_code(packet) ==
        A2DP_SUBEVENT_STREAM_RELEASED) {
      conn->stream_state = STREAM_STATE_CLOSED;
      conn->local_seid = 0;
    } else {
      conn->stream_state = STREAM_STATE_PAUSED;
    }
    if (active_a2dp_cid == cid) switch_active_stream();
    break;
  }

  case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED: {
    const uint16_t cid =
        a2dp_subevent_signaling_connection_released_get_a2dp_cid(packet);
    a2dp_connection_t *conn = get_a2dp_connection(cid);
    if (!conn) break;

    printf("[bt] A2DP disconnected for cid 0x%04x\n", cid);
    memset(conn, 0, sizeof(*conn));
    if (active_a2dp_cid == cid) switch_active_stream();

    update_discoverability();
    if (count_a2dp_connections() == 0) {
      avrcp_connect_cancel();
      audio_engine_play_sound(UI_SOUND_DISCONNECT);
    }
    break;
  }

  default:
    break;
  }
}

// ============================================================================
// AVRCP events
// ============================================================================

static uint8_t clamp_step_volume(uint8_t current, int delta) {
  int volume = (int)current + delta;
  if (volume < 0) return 0;
  if (volume > 127) return 127;
  return (uint8_t)volume;
}

static void avrcp_packet_handler(uint8_t packet_type, uint16_t channel,
                                 uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;

  if (packet_type != HCI_EVENT_PACKET) return;
  if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

  switch (hci_event_avrcp_meta_get_subevent_code(packet)) {
  case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED: {
    const uint16_t cid =
        avrcp_subevent_connection_established_get_avrcp_cid(packet);
    const uint8_t status =
        avrcp_subevent_connection_established_get_status(packet);

    if (status != ERROR_CODE_SUCCESS) {
      printf("[avrcp] Connection FAILED: 0x%02x\n", status);
      return;
    }

    bd_addr_t addr;
    avrcp_subevent_connection_established_get_bd_addr(packet, addr);
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    if (!conn) conn = get_avrcp_for_addr(addr);
    if (!conn) conn = get_free_avrcp_connection();
    if (!conn) {
      printf("[avrcp] No free AVRCP slot, rejecting cid 0x%04x\n", cid);
      avrcp_disconnect(cid);
      return;
    }

    memset(conn, 0, sizeof(*conn));
    conn->avrcp_cid = cid;
    conn->volume = 127;
    conn->con_handle =
        avrcp_subevent_connection_established_get_con_handle(packet);
    memcpy(conn->addr, addr, BD_ADDR_LEN);
    printf("[avrcp] Connected: cid 0x%04x, addr %s\n", cid,
           bd_addr_to_str(conn->addr));

    const uint8_t sup_status = avrcp_target_support_event(
        cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
    if (sup_status != ERROR_CODE_SUCCESS) {
      printf("[avrcp-target] support_event failed: 0x%02x\n", sup_status);
    }
    avrcp_target_volume_changed(cid, conn->volume);
    const uint8_t cap_status = avrcp_controller_get_supported_events(cid);
    if (cap_status != ERROR_CODE_SUCCESS) {
      printf("[avrcp] get_supported_events failed: 0x%02x\n", cap_status);
    }
    sync_engine_volume();
    break;
  }

  case AVRCP_SUBEVENT_CONNECTION_RELEASED: {
    const uint16_t cid =
        avrcp_subevent_connection_released_get_avrcp_cid(packet);
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    if (conn) memset(conn, 0, sizeof(*conn));
    printf("[avrcp] Disconnected: cid 0x%04x\n", cid);
    sync_engine_volume();
    break;
  }

  default:
    printf("[avrcp] Subevent 0x%02x\n",
           hci_event_avrcp_meta_get_subevent_code(packet));
    break;
  }
}

static void avrcp_controller_packet_handler(uint8_t packet_type,
                                            uint16_t channel, uint8_t *packet,
                                            uint16_t size) {
  (void)channel;
  (void)size;

  if (packet_type != HCI_EVENT_PACKET) return;
  if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

  switch (hci_event_avrcp_meta_get_subevent_code(packet)) {
  case AVRCP_SUBEVENT_GET_CAPABILITY_EVENT_ID: {
    bt_avrcp_state_t *conn = get_avrcp_connection(
        avrcp_subevent_get_capability_event_id_get_avrcp_cid(packet));
    const uint8_t event_id =
        avrcp_subevent_get_capability_event_id_get_event_id(packet);
    if (conn && event_id < 16) {
      conn->supported_notifications |= (uint16_t)(1u << event_id);
    }
    break;
  }

  case AVRCP_SUBEVENT_GET_CAPABILITY_EVENT_ID_DONE: {
    const uint16_t cid =
        avrcp_subevent_get_capability_event_id_done_get_avrcp_cid(packet);
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    if (conn) {
      printf("[avrcp] Remote TG events: 0x%04x\n",
             conn->supported_notifications);
      if (conn->supported_notifications &
          (1u << AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED)) {
        avrcp_controller_enable_notification(
            cid, AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED);
      }
      if (conn->supported_notifications &
          (1u << AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED)) {
        avrcp_controller_enable_notification(
            cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
      }
    }
    break;
  }

  case AVRCP_SUBEVENT_NOTIFICATION_STATE:
    printf("[avrcp] Notification 0x%02x %s (status 0x%02x)\n",
           avrcp_subevent_notification_state_get_event_id(packet),
           avrcp_subevent_notification_state_get_enabled(packet) ? "ENABLED"
                                                                 : "DISABLED",
           avrcp_subevent_notification_state_get_status(packet));
    break;

  case AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED: {
    bt_avrcp_state_t *conn = get_avrcp_connection(
        avrcp_subevent_notification_volume_changed_get_avrcp_cid(packet));
    const uint8_t vol =
        avrcp_subevent_notification_volume_changed_get_absolute_volume(packet);
    if (conn && !conn->abs_volume) {
      conn->volume = vol;
      sync_engine_volume();
    }
    printf("[avrcp] Remote TG volume: %u/127\n", vol);
    break;
  }

  case AVRCP_SUBEVENT_NOTIFICATION_PLAYBACK_STATUS_CHANGED: {
    bt_avrcp_state_t *conn = get_avrcp_connection(
        avrcp_subevent_notification_playback_status_changed_get_avrcp_cid(
            packet));
    if (conn) {
      conn->playing =
          avrcp_subevent_notification_playback_status_changed_get_play_status(
              packet) == AVRCP_PLAYBACK_STATUS_PLAYING;
      conn->playback_status_known = true;
    }
    break;
  }

  default:
    printf("[avrcp-ctrl] Subevent 0x%02x\n",
           hci_event_avrcp_meta_get_subevent_code(packet));
    break;
  }
}

static void avrcp_target_packet_handler(uint8_t packet_type, uint16_t channel,
                                        uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;

  if (packet_type != HCI_EVENT_PACKET) return;
  if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

  switch (hci_event_avrcp_meta_get_subevent_code(packet)) {
  case AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED: {
    const uint16_t cid =
        avrcp_subevent_notification_volume_changed_get_avrcp_cid(packet);
    const uint8_t vol =
        avrcp_subevent_notification_volume_changed_get_absolute_volume(packet);
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    if (conn) {
      conn->volume = vol;
      conn->abs_volume = true;
      sync_engine_volume();
    } else {
      printf("[avrcp-target] WARN: unknown cid 0x%04x\n", cid);
    }
    printf("[avrcp-target] Volume set to %u/127 for cid 0x%04x\n", vol, cid);
    break;
  }

  case AVRCP_SUBEVENT_OPERATION: {
    const uint16_t cid = avrcp_subevent_operation_get_avrcp_cid(packet);
    const uint8_t op = avrcp_subevent_operation_get_operation_id(packet);
    const bool pressed =
        avrcp_subevent_operation_get_button_pressed(packet) > 0;
    printf("[avrcp-target] Operation 0x%02x (%s)\n", op,
           pressed ? "PRESS" : "RELEASE");
    if (!pressed) break;
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    if (!conn) break;
    if (op == AVRCP_OPERATION_ID_VOLUME_UP) {
      conn->volume = clamp_step_volume(conn->volume, VOLUME_STEP);
      avrcp_target_volume_changed(cid, conn->volume);
      sync_engine_volume();
    } else if (op == AVRCP_OPERATION_ID_VOLUME_DOWN) {
      conn->volume = clamp_step_volume(conn->volume, -VOLUME_STEP);
      avrcp_target_volume_changed(cid, conn->volume);
      sync_engine_volume();
    }
    break;
  }

  case AVRCP_SUBEVENT_PLAY_STATUS_QUERY: {
    const uint16_t cid = avrcp_subevent_play_status_query_get_avrcp_cid(packet);
    bt_avrcp_state_t *conn = get_avrcp_connection(cid);
    const avrcp_playback_status_t st =
        (conn && conn->playing)  ? AVRCP_PLAYBACK_STATUS_PLAYING
        : (active_a2dp_cid != 0) ? AVRCP_PLAYBACK_STATUS_PLAYING
                                 : AVRCP_PLAYBACK_STATUS_PAUSED;
    avrcp_target_play_status(cid, 0xFFFFFFFFu, 0xFFFFFFFFu, st);
    break;
  }

  default:
    printf("[avrcp-target] Subevent 0x%02x\n",
           hci_event_avrcp_meta_get_subevent_code(packet));
    break;
  }
}

// ============================================================================
// HCI events
// ============================================================================

static void hci_packet_handler(uint8_t packet_type, uint16_t channel,
                               uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;

  if (packet_type != HCI_EVENT_PACKET) return;

  switch (hci_event_packet_get_type(packet)) {
  case BTSTACK_EVENT_STATE:
    if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
      if (!audio_engine_start()) {
        printf("[bt] ERROR: Audio engine start request failed\n");
      }
      bd_addr_t local_addr;
      gap_local_bd_addr(local_addr);
      printf("[bt] BTstack up and running on %s\n", bd_addr_to_str(local_addr));
      printf("[bt] Device name: %s\n", BT_DEVICE_NAME);
      update_discoverability();
      reconnect_start();
      audio_engine_play_sound(UI_SOUND_POWERUP);
    }
    break;

  case HCI_EVENT_PIN_CODE_REQUEST: {
    printf("[bt] PIN code request - using '0000'\n");
    bd_addr_t addr;
    hci_event_pin_code_request_get_bd_addr(packet, addr);
    gap_pin_code_response(addr, "0000");
    break;
  }

  case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
    printf("[bt] SSP user confirmation request - auto-accepting\n");
    bd_addr_t addr;
    hci_event_user_confirmation_request_get_bd_addr(packet, addr);
    gap_ssp_confirmation_response(addr);
    break;
  }

  default:
    break;
  }
}

// ============================================================================
// Initialization
// ============================================================================

bool bt_audio_init(void) {
  printf("[bt] Initializing Bluetooth Audio\n");

  l2cap_init();
  sdp_init();

  a2dp_sink_init();
  a2dp_sink_register_packet_handler(&a2dp_sink_packet_handler);
  a2dp_sink_register_media_handler(&handle_l2cap_media_data_packet);

  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    avdtp_stream_endpoint_t *endpoint = a2dp_sink_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_SBC, media_sbc_codec_capabilities,
        sizeof(media_sbc_codec_capabilities), sbc_codec_configuration[i],
        sizeof(sbc_codec_configuration[i]));
    if (!endpoint) {
      printf("[bt] ERROR: Failed to create A2DP stream endpoint %d\n", i);
      return false;
    }
    const uint8_t seid = avdtp_local_seid(endpoint);
#if ENABLE_DELAY_REPORTING
    avdtp_sink_register_delay_reporting_category(seid);
#endif
    printf("[bt] A2DP Sink SEID created: %u\n", seid);
  }

  avrcp_init();
  avrcp_controller_init();
  avrcp_target_init();
  avrcp_register_packet_handler(&avrcp_packet_handler);
  avrcp_controller_register_packet_handler(&avrcp_controller_packet_handler);
  avrcp_target_register_packet_handler(&avrcp_target_packet_handler);

  memset(sdp_avdtp_sink_service_buffer, 0,
         sizeof(sdp_avdtp_sink_service_buffer));
  a2dp_sink_create_sdp_record(sdp_avdtp_sink_service_buffer,
                              sdp_create_service_record_handle(),
                              AVDTP_SINK_FEATURE_MASK_HEADPHONE, NULL, NULL);
  sdp_register_service(sdp_avdtp_sink_service_buffer);

  memset(sdp_avrcp_controller_service_buffer, 0,
         sizeof(sdp_avrcp_controller_service_buffer));
  const uint16_t controller_features =
      (1 << AVRCP_CONTROLLER_SUPPORTED_FEATURE_CATEGORY_PLAYER_OR_RECORDER);
  avrcp_controller_create_sdp_record(sdp_avrcp_controller_service_buffer,
                                     sdp_create_service_record_handle(),
                                     controller_features, NULL, NULL);
  sdp_register_service(sdp_avrcp_controller_service_buffer);

  memset(sdp_avrcp_target_service_buffer, 0,
         sizeof(sdp_avrcp_target_service_buffer));
  const uint16_t target_features =
      (1 << AVRCP_TARGET_SUPPORTED_FEATURE_CATEGORY_MONITOR_OR_AMPLIFIER);
  avrcp_target_create_sdp_record(sdp_avrcp_target_service_buffer,
                                 sdp_create_service_record_handle(),
                                 target_features, NULL, NULL);
  sdp_register_service(sdp_avrcp_target_service_buffer);

  memset(device_id_sdp_service_buffer, 0, sizeof(device_id_sdp_service_buffer));
  device_id_create_sdp_record(
      device_id_sdp_service_buffer, sdp_create_service_record_handle(),
      DEVICE_ID_VENDOR_ID_SOURCE_BLUETOOTH, 0x0001, 0x0001, 0x0001);
  sdp_register_service(device_id_sdp_service_buffer);

  gap_set_local_name(BT_DEVICE_NAME);
  gap_set_class_of_device(BT_CLASS_OF_DEVICE);

  hci_event_callback_registration.callback = &hci_packet_handler;
  hci_add_event_handler(&hci_event_callback_registration);

  gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
  gap_ssp_set_auto_accept(1);

  printf("[bt] Bluetooth Audio initialized\n");
  return true;
}

// ============================================================================
// Button commands
// ============================================================================

static bt_avrcp_state_t *get_active_avrcp_connection(void) {
  const uint16_t cids[] = {active_a2dp_cid, last_active_a2dp_cid};
  for (unsigned i = 0; i < sizeof(cids) / sizeof(cids[0]); i++) {
    a2dp_connection_t *a2dp = get_a2dp_connection(cids[i]);
    if (a2dp) {
      bt_avrcp_state_t *avrcp = get_avrcp_for_addr(a2dp->addr);
      if (avrcp) return avrcp;
    }
  }
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (avrcp_connections[i].avrcp_cid != 0) return &avrcp_connections[i];
  }
  return NULL;
}

static bool device_is_playing(const bt_avrcp_state_t *avrcp) {
  if (avrcp->playback_status_known) return avrcp->playing;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid != 0 &&
        a2dp_connections[i].stream_state == STREAM_STATE_PLAYING &&
        bd_addr_cmp(a2dp_connections[i].addr, avrcp->addr) == 0) {
      return true;
    }
  }
  return false;
}

void bt_audio_cmd_play_pause(void) {
  bt_avrcp_state_t *avrcp = get_active_avrcp_connection();
  if (!avrcp) return;
  if (device_is_playing(avrcp)) {
    avrcp_controller_pause(avrcp->avrcp_cid);
    printf("[bt] Button: Sent PAUSE\n");
  } else {
    avrcp_controller_play(avrcp->avrcp_cid);
    printf("[bt] Button: Sent PLAY\n");
  }
}

void bt_audio_cmd_mute(void) {
  hardware_muted = !hardware_muted;
  i2s_output_set_mute(hardware_muted);
  audio_engine_set_mute(hardware_muted);

  bt_avrcp_state_t *avrcp = get_active_avrcp_connection();
  if (avrcp) avrcp_controller_mute(avrcp->avrcp_cid);
}

void bt_audio_cmd_next(void) {
  bt_avrcp_state_t *avrcp = get_active_avrcp_connection();
  if (!avrcp) return;
  avrcp_controller_forward(avrcp->avrcp_cid);
  printf("[bt] Button: Next Song\n");
}

void bt_audio_cmd_prev(void) {
  bt_avrcp_state_t *avrcp = get_active_avrcp_connection();
  if (!avrcp) return;
  avrcp_controller_backward(avrcp->avrcp_cid);
  printf("[bt] Button: Previous Song\n");
}

// With absolute volume we own the gain and tell the phone; otherwise the
// phone scales the audio and we just ask it to step.
static void step_volume(int delta) {
  bt_avrcp_state_t *avrcp = get_active_avrcp_connection();
  if (!avrcp) return;

  if (!avrcp->abs_volume) {
    if (delta > 0) {
      avrcp_controller_volume_up(avrcp->avrcp_cid);
    } else {
      avrcp_controller_volume_down(avrcp->avrcp_cid);
    }
    printf("[bt] Button: Volume %s (passthrough)\n", delta > 0 ? "UP" : "DOWN");
    return;
  }

  avrcp->volume = clamp_step_volume(avrcp->volume, delta);
  avrcp_target_volume_changed(avrcp->avrcp_cid, avrcp->volume);
  sync_engine_volume();
  printf("[bt] Button: Volume %s (now %u)\n", delta > 0 ? "UP" : "DOWN",
         avrcp->volume);
}

void bt_audio_cmd_vol_up(void) {
  step_volume(VOLUME_STEP);
}

void bt_audio_cmd_vol_down(void) {
  step_volume(-VOLUME_STEP);
}

static void disconnect_all(void) {
  hci_con_handle_t handles[2 * MAX_CONNECTIONS];
  int count = 0;
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    if (a2dp_connections[i].a2dp_cid != 0) {
      handles[count++] = a2dp_connections[i].con_handle;
    }
    if (avrcp_connections[i].avrcp_cid != 0) {
      handles[count++] = avrcp_connections[i].con_handle;
    }
  }
  for (int i = 0; i < count; i++) {
    bool seen = false;
    for (int j = 0; j < i; j++)
      seen |= handles[j] == handles[i];
    if (!seen) gap_disconnect(handles[i]);
  }
}

void bt_audio_cmd_pairing(void) {
  printf("[bt] Button: Entering Pairing Mode\n");
  reconnect_stop();
  avrcp_connect_cancel();
  disconnect_all();
  gap_discoverable_control(1);
  led_status_set(LED_STATE_DISCOVERABLE);
  audio_engine_play_sound(UI_SOUND_POWERUP);
}

void bt_audio_cmd_forget_devices(void) {
  printf("[bt] Button: Forgetting all paired devices\n");
  reconnect_stop();
  avrcp_connect_cancel();
  disconnect_all();
  gap_delete_all_link_keys();
  forget_last_device();
  gap_discoverable_control(1);
  led_status_set(LED_STATE_DISCOVERABLE);
  audio_engine_play_sound(UI_SOUND_FORGET);
}
