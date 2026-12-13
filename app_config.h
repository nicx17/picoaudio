#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/**
 * ==========================================
 * BLUETOOTH RECEIVER CONFIGURATION
 * ==========================================
 *
 * Edit this file to easily customize your receiver!
 */

// The Bluetooth name of your device (visible to phones during pairing)
#define BT_DEVICE_NAME "CAR"

// 0x240418 = Headphones, 0x240420 = Car Audio (phones show a car icon)
#ifndef BT_CLASS_OF_DEVICE
#define BT_CLASS_OF_DEVICE 0x240418
#endif

// Max simultaneous BT connections (1 or 2)
#define MAX_CONNECTIONS 1

// SBC quality ceiling (2-53). Lower values use less airtime, which makes the
// link more robust in high-interference areas (e.g. 45 or 35).
#ifndef BT_SBC_MAX_BITPOOL
#define BT_SBC_MAX_BITPOOL 53
#endif

// UI Sound Synthesizer Enable
// Set to 1 to enable the synthesizer, 0 to disable.
#ifndef ENABLE_UI_SOUNDS
#define ENABLE_UI_SOUNDS 1
#endif

// UI Sound Volume (16-bit PCM amplitude)
// Max is 32767. 50 provides a comfortable quiet chime.
#ifndef UI_SOUND_VOLUME
#define UI_SOUND_VOLUME 200
#endif

// Reconnect to the last connected phone after boot (0 = off)
#ifndef AUTO_RECONNECT_ATTEMPTS
#define AUTO_RECONNECT_ATTEMPTS 3
#endif
#define AUTO_RECONNECT_RETRY_MS 5000

// Report output latency to phones so video stays lip-synced
#ifndef ENABLE_DELAY_REPORTING
#define ENABLE_DELAY_REPORTING 1
#endif

// Reboot automatically if either core hangs
#ifndef ENABLE_WATCHDOG
#define ENABLE_WATCHDOG 1
#endif
#define WATCHDOG_TIMEOUT_MS 4000

// Hold the pairing button this long to forget all paired phones
#define FORGET_DEVICES_HOLD_MS 5000

// Enable latency logging (prints latency metrics every ~500ms)
// Set to 1 to enable, 0 to disable.
#ifndef ENABLE_LATENCY_LOGGING
#define ENABLE_LATENCY_LOGGING 0
#endif

#endif // APP_CONFIG_H
