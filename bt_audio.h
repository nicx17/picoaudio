/*
 * bt_audio.h - Bluetooth A2DP Sink + AVRCP Controller/Target (core 0)
 */

#ifndef BT_AUDIO_H
#define BT_AUDIO_H

#include <stdbool.h>

bool bt_audio_init(void);

// Button Command Handlers
void bt_audio_cmd_play_pause(void);
void bt_audio_cmd_mute(void);
void bt_audio_cmd_vol_up(void);
void bt_audio_cmd_vol_down(void);
void bt_audio_cmd_next(void);
void bt_audio_cmd_prev(void);
void bt_audio_cmd_pairing(void);
void bt_audio_cmd_forget_devices(void);

#endif // BT_AUDIO_H
