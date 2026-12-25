# Muse Gadget — Waveshare ESP32-S3-Touch-LCD-1.54 Port

Community port of the [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)
to the **Waveshare ESP32-S3-Touch-LCD-1.54** (touch version), a board not in the
official supported list (only the ePaper variant is).

> Based on facebookincubator/muse-gadget-sdk, licensed under **Apache-2.0**.
> This repository contains only the porting layer and modifications; all
> original SDK code remains © Meta / its contributors under Apache-2.0.
> Not affiliated with or endorsed by Meta or Waveshare.

## Hardware

- ESP32-S3R8, 16MB Flash, 8MB OPI PSRAM
- ST7789 SPI LCD 240×240, CST816 touch
- ES8311 (DAC) + ES7210 (ADC) audio, onboard speaker/mic
- Battery with ADC sensing, QMI8658 IMU, microSD slot

## What's included

| File | Purpose |
|---|---|
| `board_waveshare_s3_lcd154.c` | Board definition (display, touch, audio, battery, buttons) + built-in TTS provider |
| `sdkconfig.muse-waveshare-s3-lcd154` | Board sdkconfig overlay |
| `lcd154-port.patch` | Kconfig/CMake/registration patch against the SDK tree |
| `muse_audio.c` | Audio path with diagnostic logging |
| `muse_chat_session.cpp` | Chat session (reply playback) |
| `avatar_sync.c` | Avatar sync with lowered RAM threshold (24KB) for this board |
| `tts_server.py` / `install.command` | Optional self-hosted EdgeTTS server (zh-TW HsiaoChen voice) |

## Key findings while porting

- The SDK ships **no TTS provider** — replies are silent captions by default.
  This port registers a provider: self-hosted EdgeTTS first (4s timeout),
  Google Translate TTS as fallback.
- ES8311 needs `.use_mclk = true` on this board or the speaker stays silent.
- Internal RAM is tight (~23–30KB free when connected): TTS buffers must live
  in PSRAM (`EXT_RAM_BSS_ATTR`, `xTaskCreateWithCaps`), overlay sets
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`, and avatar-sync's busy
  threshold is lowered from 48KB to 24KB or avatar refresh never runs.
- Battery divider is 3×, not 2×.

## Build

Requires ESP-IDF v6.0.3 and an SDK token from gadgets.muse.ai
(never commit your token).

```bash
git clone https://github.com/facebookincubator/muse-gadget-sdk
cd muse-gadget-sdk
git apply /path/to/lcd154-port.patch
cp board_waveshare_s3_lcd154.c esp32/components/muse/boards/
cp sdkconfig.muse-waveshare-s3-lcd154 esp32/devices/
cp muse_audio.c muse_chat_session.cpp esp32/components/muse/
cp avatar_sync.c esp32/main/
cd esp32
export SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-waveshare-s3-lcd154;devices/sdkconfig.muse-avatar-sync;devices/sdkconfig.muse-avatar-animations;$HOME/.config/muse-gadgets/sdkconfig.sdk_token"
idf.py -B build-muse-waveshare-s3-lcd154 set-target esp32s3
idf.py -B build-muse-waveshare-s3-lcd154 build
idf.py -B build-muse-waveshare-s3-lcd154 -p COM7 flash
```

Then pair via Muse app → Settings → Devices → Developer mode,
set up Wi-Fi, and optionally Settings → Avatar → Source: My Muse.

## License

Apache-2.0, same as the upstream SDK.
