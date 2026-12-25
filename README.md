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

---

# Muse Gadget — 微雪 ESP32-S3-Touch-LCD-1.54 移植版

社群移植版：將 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)
移植到**微雪 ESP32-S3-Touch-LCD-1.54**（觸控版），此板不在官方支援清單內
（官方僅支援 ePaper 版）。

> 基於 facebookincubator/muse-gadget-sdk，授權 **Apache-2.0**。
> 本 repo 僅含移植層與修改；原 SDK 程式碼版權屬 Meta 及其貢獻者，
> 依 Apache-2.0 授權。與 Meta、微雪無隸屬或背書關係。

## 硬體

- ESP32-S3R8、16MB Flash、8MB OPI PSRAM
- ST7789 SPI 螢幕 240×240、CST816 觸控
- ES8311（DAC）+ ES7210（ADC）音訊、內建喇叭/麥克風
- 電池 ADC 偵測、QMI8658 IMU、microSD 槽

## 內容

| 檔案 | 用途 |
|---|---|
| `board_waveshare_s3_lcd154.c` | 板型定義（螢幕、觸控、音訊、電池、按鍵）+ 內建 TTS provider |
| `sdkconfig.muse-waveshare-s3-lcd154` | 板型 sdkconfig overlay |
| `lcd154-port.patch` | 對 SDK 樹的 Kconfig/CMake/註冊 patch |
| `muse_audio.c` | 音訊路徑（含診斷 log） |
| `muse_chat_session.cpp` | 聊天工作階段（回話播放） |
| `avatar_sync.c` | 形象圖同步（RAM 門檻降至 24KB） |
| `tts_server.py` / `install.command` | 選配自架 EdgeTTS 服務（台灣女聲曉臻） |

## 移植關鍵發現

- SDK **不附 TTS provider**，回話預設是靜音字幕。本移植註冊 provider：
  自架 EdgeTTS 優先（4 秒逾時），Google 翻譯 TTS 備援。
- ES8311 在此板需 `.use_mclk = true`，否則喇叭無聲。
- 內部 RAM 緊（連線後約剩 23–30KB）：TTS buffer 必須放 PSRAM
  （`EXT_RAM_BSS_ATTR`、`xTaskCreateWithCaps`），overlay 設定
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`，avatar-sync 門檻由 48KB
  降至 24KB，否則形象圖永遠不更新。
- 電池分壓是 3 倍，不是 2 倍。

## 建置

需 ESP-IDF v6.0.3 與 gadgets.muse.ai 的 SDK token（勿 commit token）。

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

之後用 Muse App → Settings → Devices → Developer mode 配對，
設定 Wi-Fi，選配 Settings → Avatar → Source: My Muse。

## 授權

Apache-2.0，與上游 SDK 相同。
