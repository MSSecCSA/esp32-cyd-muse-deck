<!--
Copyright (c) Meta Platforms, Inc. and affiliates. (Upstream Muse Gadget SDK)
Copyright (c) 2026 Ben Moore (MSSecCSA) (CYD Desk Command Deck derivative work)

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Modified 2026 by Ben Moore (MSSecCSA): replaced upstream multi-platform README
with CYD Desk Command Deck documentation while retaining Meta Muse SDK
attribution, Gadget SDK Terms links, and third-party license attributions.
-->

<p align="center">
  <img src="docs/images/hero-banner.svg" alt="CYD Desk Command Deck — Meta Muse AI Companion on ESP32-2432S028R" width="100%" />
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Hardware-ESP32--2432S028R%20(CYD)-facc15?style=for-the-badge&logo=espressif&logoColor=000" alt="ESP32-2432S028R CYD" />
  <img src="https://img.shields.io/badge/ESP--IDF-v6.0.3-0ea5e9?style=for-the-badge&logo=espressif&logoColor=fff" alt="ESP-IDF v6.0.3" />
  <img src="https://img.shields.io/badge/Meta-Muse%20Gadget%20SDK-8b5cf6?style=for-the-badge" alt="Meta Muse Gadget SDK" />
  <img src="https://img.shields.io/badge/Home%20Assistant-MQTT%20Discovery-10b981?style=for-the-badge&logo=homeassistant&logoColor=fff" alt="Home Assistant MQTT" />
  <img src="https://img.shields.io/badge/PSRAM-Not%20Required-22c55e?style=for-the-badge" alt="No PSRAM Required" />
  <img src="https://img.shields.io/badge/License-Apache--2.0-64748b?style=for-the-badge" alt="Apache-2.0 License" />
</p>

<p align="center">
  <a href="#-why-this-project">Features</a> •
  <a href="#-system-architecture">Architecture</a> •
  <a href="#-hardware--recommended-add-ons">Hardware &amp; Add-Ons</a> •
  <a href="#-5-minute-onboarding">Onboarding</a> •
  <a href="#-using-an-ai-coding-agent-10x-setup-prompt">AI Agent Prompt</a> •
  <a href="#-contributing--community">Contributing</a> •
  <a href="#-license--attribution">License &amp; Attribution</a>
</p>

---

## ✨ Why This Project?

Most **$12 ESP32-2432S028R ("Cheap Yellow Display" / CYD)** projects barely scratch the surface of the board. **CYD Desk Command Deck** pushes every onboard peripheral — TFT display, resistive touchscreen, microSD slot, rear RGB LED halo, ambient light sensor, onboard speaker amplifier, and expansion headers — to its limit on a **zero-PSRAM ESP32** (~73 KB internal SRAM / ~47 KB DMA free while connected!).

Built on Meta's open source [`facebookincubator/muse-gadget-sdk`](https://github.com/facebookincubator/muse-gadget-sdk), it turns a CYD into an always-on **AI Desk Companion, Smart Home Controller, and Interactive Touch Deck**.

| Capability | What It Does on Your Desk |
|---|---|
| 🤖 **Live 6-Pose Muse Avatar** | Streams your Muse agent's 256×256 still portrait straight to `/sdcard` (0 B permanent SRAM) and auto-switches across **6 dynamic poses** (`idle`, `waking`, `working`, `making_something`, `waiting_for_subagents`, `milestone_level_up`). Polls `updated_ms` every 30 min so outfit updates refresh automatically! |
| 🏠 **Home Assistant MQTT Auto-Discovery** | Zero-dependency pure-lwIP MQTT 3.1.1 client (allocated on demand) that auto-discovers **11 native HA entities** (RGB Halo, Backlight, Auto-Brightness, Ambient Light %, Screen View, Avatar Pose, Chime, Avatar Sync, Wi-Fi RSSI, Free Memory, Muse Status) + custom `ha:` touch triggers! |
| 🎛️ **4-Tab Touch Command Deck** | **`DECK`** (6 customizable macro tiles + push-to-talk + full-screen reply reader), **`CARD`** (320×240 JPEGs, rich notifications, Pomodoro/Focus Timer, offline SD gallery), **`DRAW`** (touch sketchpad uploaded directly to your Muse VM), and **`SYS`** (telemetry, 3-point touch calibration, clock, RGB/audio tests). |
| 💾 **USB-Accessible MicroSD Vault** | Supports FAT32 cards up to 512 GB (`LX512` tested) with in-place FAT32 formatting, bidirectional Muse VM file sync, and direct USB file/image pushing via `tools/cyd_cli.py` — **never pull the SD card again**. |
| 💡 **Smart Lighting & Display Polish** | Flicker-free HUD rail, NVS-persisted `BGR`/`RGB` + rotation + 3-point auto-axis touch calibration, rear RGB mood halo, and LCD edge-bleed-compensated front LDR (`0 dB` ADC curve) for smooth auto-dimming. |
| 🔊 **Plug-In Speaker, Spoken TTS & Voice Notes** | Zero-DMA `dac_oneshot` + exact `16,000 Hz` `gptimer` (4 KB ring) on `SC8002B` (`GPIO26`) for click-free chimes, SD WAVs, and fast LAN HTTP TTS playback (`play_url` / `cyd/<id>/audio/set`), plus an **INMP441 I2S MEMS mic** with DC-blocking HPF, soft limiter, SD-buffered voice notes (`STOP & SEND`), and remote physical-button `ptt` + `reply` hooks! |

---

## 🧭 System Architecture

```mermaid
flowchart LR
    subgraph CYD["ESP32-2432S028R (Zero PSRAM · ~47 KB Free DMA)"]
        UI["4-Tab Touch UI + Avatar HUD<br/>ILI9341 DMA + XPT2046"]
        SD["MicroSD Vault (/sdcard)<br/>avatar.jpg · 6 poses · deck.json"]
        SNS["Peripherals<br/>LDR · RGB Halo · DAC Spk · I2S Mic"]
        NET["Noise / WebSocket Client<br/>+ On-Demand lwIP MQTT 3.1.1"]
        UI <--> SD
        UI <--> SNS
        UI <--> NET
    end

    MUSE["Meta Muse AI Cloud<br/>Agent Chat · Identity · Tools · VM Files"]
    HA["Home Assistant + MQTT Broker<br/>11 Auto-Discovered Entities + Triggers"]
    PC["Host PC (USB Serial CLI)<br/>setup_cyd.py · cyd_cli.py · ffmpeg"]

    NET <== "Encrypted Noise/WS" ==> MUSE
    NET <== "Local LAN TCP :1883" ==> HA
    CYD <== "115200 Serial / 460800 Flash" ==> PC
```

---

## 📱 On-Device Views & Touch UI

| View | Purpose | Highlights |
|---|---|---|
| **Avatar Companion** | Default desk view | Full-height `240×240` cover-cropped live Muse portrait/pose on the left + flicker-free time, pose switcher, and quick-jump rail on the right |
| **`DECK` Tab** | Macro launcher & chat | Live Muse reply banner (tap for full-screen reader) + 6 JSON-configurable touch tiles (`/sdcard/cyd/deck.json`) + `HOLD TALK` push-to-talk |
| **`CARD` Tab** | Visuals & focus | Muse-pushed `320×240` JPEGs, color-coded notification cards, Focus/Pomodoro countdown timer, and offline `/sdcard/cyd/images/` gallery |
| **`DRAW` Tab** | Sketch to Muse | Lazy-allocated `300×140` sketchpad — saves `/sdcard/cyd/sketch.bmp`, uploads to your Muse VM, and asks your agent to interpret your drawing |
| **`SYS` Tab** | Controls & diagnostics | Live heap/DMA, microSD free space, LDR light bar, `BEEP` & `MIC` tests, `ROT 180`, `INVERT`, `CLOCK`, `AVATAR`, and 3-point `CALIB` wizard |
| **Ambient Clock HUD** | Minimal nightstand/desk clock | Large high-contrast time & date with auto-dimming backlight and tap-to-wake |

---

## 🛠️ Hardware & Recommended Add-Ons

### Core Setup (Works Out of the Box!)
You only need the CYD board, a USB data cable, and a microSD card to get the full touchscreen UI, live 6-pose Muse avatar, rear RGB halo, ambient light auto-dimming, and Home Assistant MQTT integration.

### Recommended Expansion Add-Ons (~$23 Total)

Unlock **push-to-talk voice notes**, **notification chimes**, **Focus Timer alarms**, and **SD WAV playback** with three inexpensive, verified parts:

| Add-On Part | Spec / Connector | Approx. Cost | What It Unlocks |
|---|---|---|---|
| **ESP32-2432S028R ("CYD")** | 2.8" ILI9341 + XPT2046 + CH340 + MicroSD | ~$12–$15 | Core desk deck (no PSRAM needed) |
| **MicroSD Card** | FAT32, 4 GB–512 GB | ~$5–$10 | Avatar cache, 6 poses, custom `deck.json`, offline gallery & WAVs |
| **Waveshare 2030 Cavity Speaker (Type B)** | 8Ω 2W, **2-pin PH1.25** connector | ~$8 | **Plug-and-play** into CYD `SPK` header (no soldering!) — chimes, alarms, WAVs |
| **INMP441 MEMS Microphone Module** | Omnidirectional I2S (pre-soldered header) | ~$7 | `HOLD TALK` voice notes to Muse + live VU meter on `I2S_NUM_1` |
| **JST MX 1.25mm 4-Pin Pigtail Set** | 26 AWG micro connectors (`CN1` & `P3`) | ~$8 | Clean, removable plug-in wiring for the INMP441 mic without soldering to the CYD PCB |

<p align="center">
  <img src="docs/images/wiring-diagram.svg" alt="CYD Speaker and INMP441 I2S Microphone Wiring Diagram" width="100%" />
</p>

<details>
<summary><strong>📋 Complete CYD GPIO Pinout Reference (Click to Expand)</strong></summary>

| Peripheral | Bus / Driver | Pins | Notes |
|---|---|---|---|
| **2.8" 320×240 ILI9341 TFT** | `SPI2_HOST` (40 MHz DMA) | `SCK=14, MOSI=13, MISO=12, CS=15, DC=2` | 8-line DMA stripe buffer (5 KB), BGR/rot/invert in NVS |
| **LCD Backlight PWM** | `LEDC0` (5 kHz) | `GPIO21` | **Do not wire on `P3`** — drives backlight |
| **XPT2046 Resistive Touch** | Bit-bang SPI | `CLK=25, MOSI=32, MISO=39, CS=33, IRQ=36` | 3-point auto-axis calibration stored in NVS |
| **MicroSD Card Vault** | `SPI3_HOST` (VSPI 16 MHz) | `SCK=18, MOSI=23, MISO=19, CS=5` | FAT32 mounted at `/sdcard` |
| **Rear RGB LED Halo** | `LEDC1` (active-low PWM) | `R=4, G=16, B=17` | Link status, Muse `led.set`, and HA MQTT light entity |
| **Front Ambient LDR** | `ADC1_CH6` (`0 dB` atten) | `GPIO34` | LCD edge-bleed compensated (`0..1050 → 100%..0%`) |
| **Onboard Speaker Amp (`SC8002B`)** | `DAC_CHAN_1` (`dac_oneshot` + `gptimer`) | `GPIO26` → `SPK` 2-pin PH1.25 | Zero-DMA 16 kHz ISR + 12 ms anti-pop ramp; Waveshare 2030 plug-in |
| **INMP441 I2S MEMS Mic** | `I2S_NUM_1` (16 kHz mono) | `SCK=27 (CN1), WS=22 (CN1), SD=35 (P3), L/R=GND (P3)` | 1-to-1 wiring via `CN1`+`P3` (no Y-splice); 20 Hz HPF + soft limiter |
| **BOOT Button** | GPIO | `GPIO0` | Tap to confirm pairing; hold 5 s to reset Wi-Fi & pairing |

</details>

### 💡 Ideas to Expand Even Further
- **3D-Printed Desk Stand / Enclosure** — Print an angled CYD stand with a rear diffuser window to bounce the RGB LED halo onto your wall and a cutout for the Waveshare cavity speaker.
- **Custom Home Assistant Deck Buttons** — Prefix any tile prompt in `/sdcard/cyd/deck.json` with `ha:` (e.g. `"ha:office_lights_toggle"`) to fire instant MQTT triggers on `cyd/<id>/button`.
- **Daily Hands-Free Pose Refresh** — Schedule `tools/cyd_cli.py sync-poses` in Task Scheduler or `cron` (~1.2 s no-op check when unchanged; auto-extracts whenever your Muse changes outfits).

---

## 🚀 5-Minute Onboarding

> [!IMPORTANT]
> Before flashing or pairing, grab a Muse **SDK Token** (`mgst_...`) from [gadgets.muse.ai/settings/sdk-tokens](https://gadgets.muse.ai/settings/sdk-tokens) and review Meta's [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms).

1. **Build & Flash** (full guide for Windows/WSL2, Linux & macOS in [**`ONBOARDING.md`**](ONBOARDING.md)):
   ```powershell
   git clone https://github.com/MSSecCSA/esp32-cyd-muse-deck.git
   cd esp32-cyd-muse-deck

   # First-time flash (460800 baud for CH340 reliability!)
   .\tools\build_and_flash.ps1 -Port COM3 -FullFlash
   ```
2. **Run the Guided Interactive Onboarding Wizard:**
   ```powershell
   uv run --with pyserial python .\tools\setup_cyd.py
   ```
   The wizard checks telemetry & microSD (with optional in-place FAT32 format), enables `BGR` colors, sets your timezone, launches 3-point touch calibration, injects your Muse SDK token, walks through Muse app pairing, syncs all 6 avatar poses, and optionally configures Home Assistant MQTT Auto-Discovery!

<details>
<summary><strong>⌨️ Daily USB CLI Cheat Sheet (`tools/cyd_cli.py`)</strong></summary>

```powershell
# Quick ~1s revision diff check (only refreshes portrait & 6 poses if updated_ms changed)
uv run --with pyserial python .\tools\cyd_cli.py sync-poses

# Force re-extract all 6 poses
uv run --with pyserial python .\tools\cyd_cli.py sync-poses --force

# Switch avatar / pose / clock / tab
uv run --with pyserial python .\tools\cyd_cli.py avatar show
uv run --with pyserial python .\tools\cyd_cli.py pose auto
uv run --with pyserial python .\tools\cyd_cli.py clock 1

# Home Assistant MQTT setup (saved in NVS)
uv run --with pyserial python .\tools\cyd_cli.py mqtt --host 192.168.1.50 --port 1883 --user ha --password SECRET

# Push files or convert & display any PNG/JPG over USB (no card removal!)
uv run --with pyserial python .\tools\cyd_cli.py sd-push my_deck.json cyd/deck.json
uv run --with pyserial --with pillow python .\tools\cyd_cli.py jpg-push photo.png cyd/images/photo.jpg --show

# Play local SD WAV or fetch & speak a LAN HTTP TTS WAV (e.g. Kokoro / Piper)
uv run --with pyserial python .\tools\cyd_cli.py wav cyd/audio/tts.wav
uv run --with pyserial python .\tools\cyd_cli.py play-url http://192.168.1.50:8765/reply.wav
uv run --with pyserial python .\tools\cyd_cli.py vol 100
uv run --with pyserial python .\tools\cyd_cli.py ptt toggle

# Diagnostics & self-test
uv run --with pyserial python .\tools\cyd_cli.py info
uv run --with pyserial python .\tools\cyd_cli.py selftest
uv run --with pyserial python .\tools\cyd_cli.py monitor
```

</details>

---

## 🤖 Using an AI Coding Agent? (10x Setup Prompt)

Using **Antigravity, Claude Code, Codex, Cursor, Copilot, Windsurf, or Muse Code** to set up your CYD? This repository includes a dedicated [**`AGENTS.md`**](AGENTS.md) hardware playbook, plus the copy-paste **meta onboarding prompt** below.

Paste this prompt into your AI coding agent right after cloning (or even before cloning!) — it encodes every real-world CYD gotcha (CH340 `460800` baud, NVS-safe flashing, `bgr=1`, DNS filter checks, 3-point touch calibration, and zero-PSRAM DMA checks) so your agent gets you paired on the **first try**:

> [!TIP]
> Copy the entire block below into your AI coding agent and let it drive the technical steps while pausing for you on human-only steps (SDK token, touchscreen taps, `BOOT` button, and optional Home Assistant MQTT).

````text
You are helping me set up and configure my ESP32-2432S028R ("Cheap Yellow Display" / CYD) using the `MSSecCSA/esp32-cyd-muse-deck` repository (built on Meta's Muse Gadget SDK).

FIRST: Read `AGENTS.md`, `README.md`, and `ONBOARDING.md` in this repo before running any commands so you follow every hardware constraint and safety rule.

OPERATING RULES (DO NOT VIOLATE):
1. Always flash CH340 CYD boards at 460800 baud (never 921600).
2. First-time flash uses `-FullFlash`; EVERY subsequent flash MUST be app-only at `0x20000` (never `erase-flash` or overwrite NVS at `0x11000`).
3. Never echo, log, or commit my Muse SDK token (`mgst_...`), Wi-Fi password, or MQTT credentials.
4. Never format my microSD card (`sd-format`) without asking for my explicit confirmation first.
5. Keep human-in-the-loop steps clear and pause whenever I need to act physically (pasting token, tapping touch targets, pressing BOOT, checking screen colors).

EXECUTE THIS PHASED ONBOARDING PLAN STEP BY STEP, VERIFYING EACH PHASE BEFORE MOVING ON:
- Phase 1 — Environment & Hardware Audit:
  - Detect my OS (Windows+WSL2 / Linux / macOS), verify `ESP-IDF v6.0.3`, `uv`, and `ffmpeg`, and auto-detect the connected CYD serial port (CH340 / ttyUSB / COMx).
  - Report what is currently detected and whether anything needs installing before proceeding.
- Phase 2 — Build & Flash:
  - Ask whether this CYD is brand new/stock (needs `-FullFlash`) or already paired (app-only `0x20000`).
  - Build and flash the firmware, then wait ~5s and verify live telemetry with `uv run --with pyserial python tools/cyd_cli.py info`.
- Phase 3 — Display, MicroSD & Touch Setup:
  - Check `sd_mounted` from `cyd_cli.py info`. If unmounted/exFAT, ask before running `sd-format`.
  - Set `bgr=1` (standard CYD color order so faces aren't blue-tinted), ask my timezone (`tz`), and launch the 3-point touch calibration wizard (`cyd_cli.py cal`), pausing while I tap the 3 crosshairs.
- Phase 4 — Muse Token & App Pairing:
  - Remind me to review https://gadgets.muse.ai/sdk-terms and grab an SDK token from https://gadgets.muse.ai/settings/sdk-tokens.
  - Guide me to inject the token (or run `tools/setup_cyd.py`), enable "Allow community devices" in the Muse app, pair `MuseGadget-CYD-XXXXXX`, and tap the physical BOOT button.
  - If Wi-Fi connects but Muse link fails DNS (`hatch.metaaivm.com`), help me check for local DNS filtering (Firewalla / Pi-hole / AdGuard).
- Phase 5 — Live 6-Pose Avatar, Optional HA MQTT & Verification:
  - Once paired (`ws=up`), run `uv run --with pyserial python -u tools/cyd_cli.py sync-poses` (if `ffmpeg` is available) or `avatar sync` to pull my Muse avatar and all 6 poses.
  - Ask if I want to connect Home Assistant MQTT Auto-Discovery (`cyd_cli.py mqtt --host ...`) and whether I have the Waveshare 2030 speaker or INMP441 mic to test (`beep` / `SYS -> MIC`).
  - Finish with `cyd_cli.py selftest` and `cyd_cli.py info`, confirming free DMA heap >= 35 KB and summarizing my working desk setup.

Start now with Phase 1.
````

---

## 🤝 Contributing & Community

Have a Cheap Yellow Display sitting in a parts bin? **Contributions, ideas, bug reports, Change Requests (CRs), and hardware mods are warmly welcomed!**

Whether you want to fix a bug, add support for another CYD revision (like the dual-USB `2432S028R` / `ST7789` or 3.5" `3248S035` panels), design a new UI widget, share a 3D-printed enclosure, or suggest a Home Assistant automation — jump right in:

- 🐛 **Found a bug or board quirk?** [Open a Bug Report](../../issues/new?template=bug_report.md) with your board revision and `cyd_cli.py info` output.
- 💡 **Have an idea, hardware add-on, or feature suggestion?** [Submit a Feature Request](../../issues/new?template=feature_request.md) — even rough ideas help shape the roadmap!
- 🔧 **Ready to submit a Pull Request / Change Request (CR)?** Read [**`CONTRIBUTING.md`**](CONTRIBUTING.md) for our no-PSRAM DMA memory guidelines, testing checklist, and Apache-2.0 contribution terms.
- 🎨 **Built a cool `deck.json` layout, HA dashboard, or 3D-printed stand?** Open an issue or PR to showcase it!

> **Keeping up with Meta's upstream SDK:** This repo retains the full upstream git history (`upstream` → `facebookincubator/muse-gadget-sdk`). To pull upstream ESP32 SDK updates:
> ```bash
> git fetch upstream && git merge upstream/main
> ```

---

## 📄 License & Attribution

- **License:** Licensed under the **Apache License, Version 2.0** — see [`LICENSE`](LICENSE).
- **Upstream Work:** Derivative work based on Meta's open source [`facebookincubator/muse-gadget-sdk`](https://github.com/facebookincubator/muse-gadget-sdk) (`Copyright (c) Meta Platforms, Inc. and affiliates.`). See [**`NOTICE`**](NOTICE) for the complete list of modified upstream files (Apache-2.0 Section 4(b)), added CYD files, and notices.
- **Muse Gadget SDK Terms:** Pairing and use of Muse SDK tokens are governed by Meta's [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms).
- **Trademarks (Apache-2.0 Section 6):** "Meta" and "Muse" are trademarks of Meta Platforms, Inc. This project is an independent community hardware customization and is not affiliated with, sponsored by, or endorsed by Meta Platforms, Inc.
- **Avatar Exclusion:** Per the upstream Muse Gadget SDK, the Apache License 2.0 does not cover the [Jollybot avatar](esp32/avatar).

<details>
<summary><strong>📜 Retained Upstream Third-Party Licenses & Credits (Click to Expand)</strong></summary>

All third-party license notices for upstream ESP32 SDK files retained in this repository are preserved intact:

| Path | Upstream | License |
|---|---|---|
| `esp32/rom/tjpgd.h` (used by `cyd_jpeg.c`) | ESP-IDF ROM TJpgDec (ChaN / Espressif) | BSD-style / ESP-IDF Apache-2.0 |
| [`esp32/components/minimp3`](esp32/components/minimp3) | [lieff/minimp3](https://github.com/lieff/minimp3) | CC0-1.0, see [`LICENSE`](esp32/components/minimp3/LICENSE) |
| [`esp32/components/muse/muse_icons_gen.h`](esp32/components/muse/muse_icons_gen.h) | [Material Icons](https://github.com/google/material-design-icons) | Apache-2.0 |
| [`esp32/components/muse/boards/`](esp32/components/muse/boards) | Panel sequences from `78/xiaozhi-esp32`, `Seeed_GFX2`, `LovyanGFX`, `Arduino_GFX`, `StackChan`, `VIEWESMART`, `waveshareteam`, `esp-mosaico` | MIT / FreeBSD / BSD-2-Clause / Apache-2.0 — see [`esp32/devices/licenses/`](esp32/devices/licenses) and file headers |
| [`esp32/components/esp_lcd_gc9107`](esp32/components/esp_lcd_gc9107) | `espressif/esp_lcd_gc9107` 2.0.0 | Apache-2.0, see [`license.txt`](esp32/components/esp_lcd_gc9107/license.txt) |
| [`esp32/components/muse_wakeword/models`](esp32/components/muse_wakeword/models) | Public-domain, CC0 and CC BY training data | See [`ATTRIBUTION.md`](esp32/components/muse_wakeword/models/ATTRIBUTION.md) |
| [`esp32/main/pixel_font.c`](esp32/main/pixel_font.c) | Adafruit GFX `glcdfont.c` | BSD-2-Clause, in file header |
| [`esp32/components/muse/fonts/`](esp32/components/muse/fonts) & [`esp32/main/fonts/`](esp32/main/fonts) | GNU Unifont 16.0.04, Noto Sans SC, Montserrat, Twemoji v16.0.1, Font Awesome 5 Free, unscii-8 | SIL OFL 1.1 / GPL-2.0+ font exception / CC-BY 4.0 / Public domain — see [`esp32/licenses/`](esp32/licenses) and `LICENSE-twemoji.txt` |
| [`xplat/tinyh264`](xplat/tinyh264) | AOSP H.264 decoder via [udevbe/tinyh264](https://github.com/udevbe/tinyh264) | Apache-2.0, see [`LICENSE`](xplat/tinyh264/LICENSE) |
| [`xplat/libvpx_vp8`](xplat/libvpx_vp8) | [libvpx](https://chromium.googlesource.com/webm/libvpx) v1.16.0 | BSD-3-Clause + [`PATENTS`](xplat/libvpx_vp8/PATENTS), see [`LICENSE`](xplat/libvpx_vp8/LICENSE) |
| [`xplat/libsbc`](xplat/libsbc), [`xplat/liblc3`](xplat/liblc3), [`xplat/lc3fx`](xplat/lc3fx) | [google/libsbc](https://github.com/google/libsbc) & [google/liblc3](https://github.com/google/liblc3) | Apache-2.0, see component `LICENSE` files |
| [`xplat/mg_link_setup/third_party/micro-ecc`](xplat/mg_link_setup/third_party/micro-ecc) | [kmackay/micro-ecc](https://github.com/kmackay/micro-ecc) | BSD-2-Clause, see [`LICENSE.txt`](xplat/mg_link_setup/third_party/micro-ecc/LICENSE.txt) |
| Build-time ESP-IDF registry components (`esp32/managed_components/`) | Espressif / respective authors | Under their respective licenses |

</details>
