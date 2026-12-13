<p align="center">
  <img src="./assets/project_icon.svg" width="150" alt="picoaudio logo">
</p>

<h1 align="center">picoaudio</h1>

<p align="center">
  <img src="https://img.shields.io/github/actions/workflow/status/nicx17/picoaudio/build.yml?style=for-the-badge" alt="Build Status">
  <img src="https://img.shields.io/badge/License-MIT-blue.svg?style=for-the-badge" alt="License">
  <img src="https://img.shields.io/badge/Platform-Raspberry%20Pi%20Pico%202%20W-red.svg?style=for-the-badge" alt="Platform">
  <img src="https://img.shields.io/badge/Language-C%2FC%2B%2B-00599C.svg?style=for-the-badge" alt="Language">
  <img src="https://img.shields.io/badge/Bluetooth-BTstack-0B5C92.svg?style=for-the-badge" alt="Bluetooth">
</p>

A Bluetooth A2DP audio receiver for the Raspberry Pi Pico 2 W. It receives Bluetooth audio and outputs 16-bit stereo PCM over I2S to a CJMCU-1334 (UDA1334A) DAC.

Built using the BTstack library and the Pico C/C++ SDK.

## Architecture & Features

- **Dual-Core Architecture:** Separates the Bluetooth stack on Core 0 (`bt_audio.c`) from the audio pipeline on Core 1 (`audio_engine.c`) via a thread-safe spinlock queue so wireless events never stall audio decoding.
- **Buffered Playback & Lip-Sync:** Buffers SBC frames and I2S DMA blocks in `audio_engine.c` for glitch-free streaming (~150 ms nominal latency) and reports output latency via AVDTP delay reporting (`ENABLE_DELAY_REPORTING`) so video stays lip-synced.
- **Multipoint Bluetooth (Dual Device):** Supports 2 simultaneous A2DP and AVRCP connections. The firmware tracks independent connection states, decodes only the active stream, and switches to the standby device when the primary stream pauses. Volume is tracked independently per device.
- **A2DP Sink & SBC Decoder:** Receives SBC encoded audio (44.1 / 48 kHz, configurable up to Bitpool 53 via `BT_SBC_MAX_BITPOOL`) and decodes it to 16-bit PCM stereo.
- **Hardware I2S Output:** Uses PIO and DMA (`i2s_output.c`) to stream decoded audio to the I2S DAC at 44.1 kHz or 48 kHz.
- **Drift Synchronization:** Uses dynamic software resampling (`btstack_resample`) to match the incoming Bluetooth clock to the RP2350 hardware I2S clock, preventing buffer under/overflows.
- **Hardware Mute & AVRCP Volume:** Physical GPIO toggles hardware mute on the DAC alongside smooth soft-mute ramping. Supports AVRCP Absolute Volume with quadratic Q16 gain ramping (click-free) and falls back to AVRCP passthrough volume for devices without Absolute Volume.
- **Non-Blocking UI Sound Synthesizer:** Mixes square-wave status tones on Core 1 (`audio_engine.c`) for boot, connect, disconnect, and forget-devices events without interrupting audio streaming.
- **Auto-Reconnect & Watchdog:** Remembers the last connected device in flash TLV storage (`AUTO_RECONNECT_ATTEMPTS`) to reconnect on boot, supports holding Pairing (GP8) for 5 seconds to forget all paired phones, hold-to-repeat on Volume Up/Down, and uses the RP2350 hardware watchdog (`ENABLE_WATCHDOG`) to reboot if either core hangs.

### Data Flow

```text
  ┌──────────┐     Bluetooth      ┌─────────────────────────────────────┐
  │          │   A2DP / SBC       │        Raspberry Pi Pico 2 W        │
  │  Phone   │ ─── ~328 kbps ──> │                                     │
  │          │   (wireless)       │  CYW43439 Radio                     │
  └──────────┘                    │       │                             │
                                  │       v                             │
                                  │ [CORE 0] BTstack (A2DP Sink)        │
                                  │       │                             │
                                  │       v (Thread-Safe Queue)         │
                                  │ [CORE 1] SBC Decoder (bitpool 53)   │
                                  │       │                             │
                                  │       v                             │
                                  │ [CORE 1] Volume Scaling (AVRCP)     │
                                  │       │                             │
                                  │       v                             │
                                  │ [CORE 1] DMA -> PIO I2S State Mach. │
                                  │       │                             │
                                  └───────┼─────────────────────────────┘
                                          │
                              GPIO 16 (BCLK)
                              GPIO 17 (WSEL)    I2S Bus (3 wires)
                              GPIO 18 (DIN)
                                          │
                                          v
                                  ┌───────────────┐
                                  │  CJMCU-1334   │
                                  │  (UDA1334A)   │
                                  │               │
                                  │  I2S -> DAC   │
                                  │       │       │
                                  │   3.5mm Jack  │
                                  └───────┼───────┘
                                          │
                                          v
                                    Speaker / Headphones
```

## Configuration & UI Sounds

Receiver behavior (device name, class of device, max connections, bitpool ceiling, auto-reconnect, delay reporting, watchdog, and UI tones) is configured in `app_config.h`. Status tones are mixed on Core 1 by `audio_engine.c`:

- `ENABLE_UI_SOUNDS` (default: `1`): Set to `0` to disable the synthesizer.
- `UI_SOUND_VOLUME` (default: `200`): Sets the 16-bit PCM amplitude of the square wave (max 32767).

## Hardware Requirements

| Component                 | Role                                |
| ------------------------- | ----------------------------------- |
| **Raspberry Pi Pico 2 W** | Main controller (RP2350 + CYW43439) |
| **CJMCU-1334** (UDA1334A) | I2S DAC                             |

## Wiring Guide

### Connection Diagram

```text
                    ┌──────────────────┐
              ┌─────┤ USB              ├─────┐
              │     └──────────────────┘     │
   UART0 TX ──┤ GP0  (1)        (40) VBUS   ├── 5V USB Power ──────> CJMCU VIN
   UART0 RX ──┤ GP1  (2)        (39) VSYS   │
              ┤ GND  (3)        (38) GND    ├── Ground ─────────────> CJMCU GND
 Play/Pause ──┤ GP2  (4)        (37) 3V3_EN  │
       Mute ──┤ GP3  (5)        (36) 3V3 OUT │
  Volume Up ──┤ GP4  (6)        (35) ADC_REF │
Volume Down ──┤ GP5  (7)        (34) GP28/A2 │
              ┤ GND  (8)        (33) GND     │
  Next Song ──┤ GP6  (9)        (32) GP27/A1 │
  Prev Song ──┤ GP7  (10)       (31) GP26/A0 │
    Pairing ──┤ GP8  (11)       (30) RUN     │
              ┤ GP9  (12)       (29) GP22    │
              ┤ GND  (13)       (28) GND     │
              ┤ GP10 (14)       (27) GP21    │
              ┤ GP11 (15)       (26) GP20    │
              ┤ GP12 (16)       (25) GP19    │
              ┤ GP13 (17)       (24) GP18    ├── I2S Data (DIN) ────> CJMCU DIN
              ┤ GND  (18)       (23) GND     │
              ┤ GP14 (19)       (22) GP17    ├── I2S WSEL ──────────> CJMCU WSEL
   DAC Mute ──┤ GP15 (20)       (21) GP16    ├── I2S BCLK ──────────> CJMCU BCLK
              └──────────────────────────────┘
                     Raspberry Pi Pico 2 W
```

### Pin Table

| Pico 2 W Pin | Physical Pin | CJMCU-1334 | Signal                |
| ------------ | ------------ | ---------- | --------------------- |
| **VBUS**     | 40           | **VIN**    | 5V USB Power          |
| **GND**      | 38           | **GND**    | Common Ground         |
| **GPIO 16**  | 21           | **BCLK**   | I2S Bit Clock         |
| **GPIO 17**  | 22           | **WSEL**   | I2S Word Select (L/R) |
| **GPIO 18**  | 24           | **DIN**    | I2S Serial Data       |

> [!NOTE]
> VBUS (5V) is used instead of 3V3. The Pico's switching 3V3 regulator introduces noise; feeding 5V to the DAC's onboard LDO provides cleaner power for the analog output.

### DAC Configuration Pins (CJMCU-1334)

Most breakout boards pull these low by default:

- **SF0 / SF1:** LOW (I2S format)
- **PLL:** LOW (Audio PLL mode)
- **DEEM:** LOW (De-emphasis OFF)
- **MUTE:** LOW (Mute OFF)

## Hardware Setup & Demo

### Project in Action

Here is the receiver in action! The Raspberry Pi Pico 2 W and the CJMCU-1334 DAC board are connected directly to a 2.1 channel sound system through the 3.5mm audio jack.

[![Watch the video](./assets/youtube_thumbnail.jpg)](https://youtu.be/_wECP0X2Tsw)

### Wiring Closeups

![Breadboard Setup](./assets/breadboard_setup.jpg)

<p align="center">
  <img src="./assets/pico_2_w_closeup.jpg" width="48%" alt="Raspberry Pi Pico 2 W Closeup">
  <img src="./assets/cjmcu_dac_closeup.jpg" width="48%" alt="CJMCU-1334 DAC Closeup">
</p>

### Serial Logs

<video src="./assets/serial_logs_demo.mp4" controls="controls" width="100%">
  Your browser does not support the video tag.
</video>

## Download Latest Firmware

You can download the pre-compiled `.uf2` firmware from the latest successful build here:
[**Download Latest Firmware (pico-audio-firmware.zip)**](https://nightly.link/nicx17/picoaudio/workflows/build.yml/main/pico-audio-firmware.zip)

_(Extract the `.zip` to find the `.uf2` file, then follow the flashing instructions below)._

## Build Instructions

1. Install and configure the Raspberry Pi Pico C/C++ SDK for the RP2350.
2. Clone the repository.
3. Build the project:

```bash
mkdir -p build && cd build
cmake -DPICO_BOARD=pico2_w ..
ninja
```

## Flashing

1. Hold the **BOOTSEL** button on the Pico 2 W while plugging in the USB cable.
2. A mass storage device named `RP2350` will mount.
3. Copy the compiled `.uf2` binary to the device:

```bash
cp build/bluetooth_audio_receiver.uf2 /run/media/$USER/RP2350/
```

4. The Pico will automatically reboot. The Bluetooth device name is configured via `BT_DEVICE_NAME` in `app_config.h` (currently `CAR`).

## LED Status Indicator

| LED State      | Meaning                            |
| -------------- | ---------------------------------- |
| **1 Hz Blink** | Discoverable / Waiting for pairing |
| **4 Hz Blink** | Connected, no active audio stream  |
| **Solid ON**   | Connected, audio streaming         |
| **OFF**        | Initialization error               |

## Troubleshooting

| Symptom                     | Cause                    | Resolution                                        |
| --------------------------- | ------------------------ | ------------------------------------------------- |
| No LED blink on boot        | CYW43 init failure       | Verify USB power, reflash `.uf2`                  |
| Volume buttons unresponsive | AVRCP sync failure       | Re-pair the device; check UART logs for `[avrcp]` |
| Audio distortion            | Floating DAC config pins | Bridge SF0 and SF1 to GND on the DAC board        |

## References

- [Adafruit UDA1334A I2S Stereo Decoder Datasheet & Guide (PDF)](https://cdn-learn.adafruit.com/downloads/pdf/adafruit-i2s-stereo-decoder-uda1334a.pdf)

## License

Licensed under the MIT License. See `LICENSE` for details.
