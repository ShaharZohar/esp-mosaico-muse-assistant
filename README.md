# ESP-Mosaico Meta Muse Assistant (`muse_assistant`)

Turn your **ESP-Mosaico** (ESP32-S31, 480×480 AMOLED touchscreen, Wi-Fi 6, ES8311 MEMS microphone & speaker) into a pocket voice AI companion powered by **Meta Muse** via the **Meta Model API** (`https://api.meta.ai/v1`).

## Screenshots

| Ready (Idle) | Listening (VAD + Stop) | Thinking |
| :---: | :---: | :---: |
| ![Idle](docs/images/idle.png) | ![Listening](docs/images/listening.png) | ![Thinking](docs/images/thinking.png) |

| Speaking | Settings |
| :---: | :---: |
| ![Speaking](docs/images/speaking.png) | ![Settings](docs/images/settings.png) |

## Features

- **Animated Muse Bot Face:** Minimalist, 480×480 R60-safe dark AMOLED interface with expressive animated states (**Idle** with periodic blinking, **Listening** with sound-wave bars, **Thinking** with glancing eyes and spark dots, **Speaking** with animated talking mouth, and **Notice/Error**).
- **Smart Voice Recording (VAD + Manual Stop):** Tap **Talk to Muse** to start speaking. Adaptive Voice Activity Detection (VAD) calibrates room noise and automatically stops ~1.8 seconds after you finish speaking (up to 12 s max), or tap the red **Stop** button to finish immediately.
- **Natural Spoken Voice Output:** Streams replies through **Meta Muse Realtime Voice 1.0** (`wss://api.meta.ai/v1/voice/realtime`, 24 kHz 16-bit PCM) into a 1.5 MB PSRAM buffer and plays them smoothly with loudness normalization through the onboard ES8311 speaker.
- **Multilingual (English & Hebrew):** Transcribes, reasons, and speaks back in the language you speak, including English and Hebrew.
- **Minimalist Controls + Settings Overlay:** Only two buttons on the home screen — **Talk to Muse / Stop** and **Settings** (live speaker volume `Vol -` / `Vol +`, configurable **Screen Timeout** `30s / 1m / 2m / 5m / Off`, `Clear Chat`, and model info).
- **Live Battery Percentage:** Reads the onboard **BQ27220** fuel gauge and displays the live battery percentage right next to the status pill (showing `+` when charging, e.g. `86%+`).
- **Screen Saver / Battery Saver:** Automatically powers off the CO5300 OLED (`DISPOFF + SLPIN`, preserving GRAM) and pauses UI rendering after the configured inactivity timeout (default **1 minute**, configurable in **Settings** and persisted in NVS), with Wi-Fi modem sleep enabled (`WIFI_PS_MIN_MODEM`). Press the top **AI button** to wake the screen instantly (`SLPOUT + DISPON`).
- **Portable PC Simulator:** Runs the same C UI controller and GSP scene natively on macOS/Linux/Windows via `mosaico.py project sim`.

## Architecture

```text
main/                         Composition root (Iris boot probe, Recovery, NVS, AI/BOOT wake, BQ27220 battery)
components/
├── app_config/               Reads Vibe Mode shared NVS (Wi-Fi + Muse config) & app-local key/timeout
├── app_display/              BSP CO5300 AMOLED display, touch, and DISPOFF/SLPIN battery-saver wake
├── app_wifi/                 ESP32-S31 Wi-Fi STA manager (WIFI_STORAGE_RAM, bounded retries)
├── app_muse_audio/           ES8311 24 kHz stereo I2S mic (VAD WAV) + speaker (normalized PCM)
├── app_muse_client/          Dedicated FreeRTOS worker for Meta Model API:
│                               • POST /v1/asr/transcribe   (muse-voice-transcribe-1.0)
│                               • POST /v1/chat/completions (muse-spark-1.3, 4-turn history)
│                               • WSS  /v1/voice/realtime   (muse-realtime-voice-1.0, 24 kHz PCM)
└── app_muse_ui/              Portable GSP UI controller, ui/main.json scene, and host/ PC sim
```

## Prerequisites

1. **ESP-Mosaico Vibe workspace:** Clone [esp-mosaico/esp-mosaico-vibe](https://github.com/esp-mosaico/esp-mosaico-vibe) and initialize its submodules:
   ```sh
   git clone https://github.com/esp-mosaico/esp-mosaico-vibe
   cd esp-mosaico-vibe
   git submodule update --init submodule/esp-mosaico-utils submodule/esp-mosaico-bsp
   ```
2. **Clone this app into `projects/muse_assistant`:**
   ```sh
   git clone https://github.com/ShaharZohar/esp-mosaico-muse-assistant.git projects/muse_assistant
   ```
3. **Host tools & pinned ESP-IDF:**
   - **Python 3.10+**, **Git 2.28+**, **CMake**, **Ninja**
   - **ESP-IDF** checked out at the workspace-pinned commit `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe` with the `esp32s31` toolchain installed (`./install.sh esp32s31`).
4. **Meta Model API Key:**
   - Sign in at [dev.meta.ai](https://dev.meta.ai), enable pay-as-you-go billing on your team, and create an API key under **API keys**.

## Build & Preview in PC Simulator

From the `esp-mosaico-vibe` workspace root with ESP-IDF activated (`. ~/esp/esp-idf/export.sh`):

```sh
# 1. Resolve managed components (esp-gsp, cjson, esp_websocket_client, etc.)
idf.py -C projects/muse_assistant -D IDF_TARGET=esp32s31 reconfigure

# 2. Launch the interactive PC simulator in your browser
python3 mosaico.py project sim --project projects/muse_assistant --interactive

# 3. Build ESP32-S31 firmware
python3 submodule/esp-mosaico-utils/mosaico-tools/skills/idf-low-noise-build/scripts/idf_low_noise_build.py \
  --project projects/muse_assistant build
```

## Install on ESP-Mosaico

Always install via `mosaico.py` (never invoke `idf.py flash` or `esptool` directly so Vibe Mode recovery partitions remain intact):

```sh
# Only needed once on a blank or unverified board:
python3 mosaico.py recover

# Install muse_assistant (app + GSP UI bundle):
python3 mosaico.py iris system-update --project projects/muse_assistant
```

## Provisioning Wi-Fi & Meta API Key

Never hardcode credentials or API keys in source files.

1. **Wi-Fi credentials:** Configure `wifi_ssid` and `wifi_password` in **Vibe Mode → Settings → Wi-Fi** (stored in `sysmeta/shared`).
2. **Meta Model API key** — choose either option:
   - **Option A (Vibe Mode):** Add `muse_api_key` in **Vibe Mode → Settings → Shared information** (optional overrides: `muse_model`, `muse_base_url`).
   - **Option B (USB Iris RPC while `muse_assistant` is running):**
     ```sh
     python3 mosaico.py iris rpc --project projects/muse_assistant 20481 1 --payload "YOUR_META_API_KEY"
     ```
     This persists the key in app-local NVS (`muse_app/api_key`) without modifying Vibe Mode's `sysmeta` partition and updates the live client immediately.

## Usage

1. Wait for the top-right status pill to show **`Ready`** (Wi-Fi connected + API key configured).
2. Tap **Talk to Muse** and speak in English or Hebrew.
3. Pause for ~1.8 seconds when finished (auto-stop), or tap the red **Stop** button immediately.
4. Watch the Muse bot face transition through **Thinking** → **Speaking** as Muse replies aloud through the onboard speaker.
5. Tap the **Settings** button (bottom-right) to adjust **Speaker Volume** (`Vol -` / `Vol +`), change the **Screen Timeout** (`30s / 1m / 2m / 5m / Off`), or **Clear Chat** history.

## License

This project is licensed under the **MIT License** — see [LICENSE](LICENSE) for details.  
Bundled DejaVu fonts carry their own license in `components/app_muse_ui/ui/fonts/LICENSE`.
