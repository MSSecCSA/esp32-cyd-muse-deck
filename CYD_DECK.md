<!--
Copyright (c) 2026 Ben Moore (MSSecCSA)
Built on Meta's Muse Gadget SDK (https://github.com/facebookincubator/muse-gadget-sdk).

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# CYD Desk Command Deck — Meta Muse Gadget SDK

Custom firmware pushing the **ESP32-2432S028R ("Cheap Yellow Display" / CYD)** to its hardware limits using Meta's [`facebookincubator/muse-gadget-sdk`](https://github.com/facebookincubator/muse-gadget-sdk) on **ESP-IDF v6.0.3** (no PSRAM required; ~73 KB internal SRAM / ~47 KB DMA free while connected over Noise/WebSocket).

This repository preserves the full upstream `facebookincubator/muse-gadget-sdk` commit history (`upstream` remote) with the custom `cyd-deck` board, firmware features, and USB CLI tools layered cleanly on top.

---

## Key Features

- **Live Muse Avatar Companion Mode + 6-Pose Auto-Switching**
  - Streams your Muse agent's 256×256 still portrait straight to `/sdcard/cyd/avatar.jpg` (0 B permanent SRAM) and renders via ESP32 ROM TJpgDec (`cyd_jpeg.c`).
  - Supports all 6 Muse video-variant poses (`idle`, `waking`, `working`, `making_something`, `waiting_for_subagents`, `milestone_level_up`) in `/sdcard/cyd/poses/` via `tools/cyd_cli.py sync-poses` + `ffmpeg`.
  - Automatically switches poses (`working` when thinking or Focus Timer active, `milestone_level_up` when timer ends, 10-minute idle rotation).
  - **Automatic `updated_ms` Revision Diff-Checking:** Polls `GET /api/gadget/identity` every 30 minutes; when your Muse changes outfit, auto-downloads the fresh portrait and prefers it over stale poses until `sync-poses` refreshes them.
- **Home Assistant MQTT Auto-Discovery (Zero External Dependencies)**
  - Pure-lwIP MQTT 3.1.1 client (`cyd_mqtt.c`) allocated on demand only when a broker is configured in NVS.
  - Auto-discovers **11 Home Assistant entities**: `Ambient Light`, `Muse Status`, `Wi-Fi Signal`, `Free Memory`, `RGB Halo`, `Screen Backlight`, `Auto Brightness`, `Screen View`, `Chime`, `Sync Muse Avatar`, and `Avatar Pose`.
  - Supports `notify/set`, `ask/set`, `timer/set`, and `ha:` Deck tile button triggers published to `cyd/<id>/button`.
- **4-Tab Touch Interface + Ambient Desk Clock HUD**
  1. **`DECK`** — Live Muse reply card (tap for Full-Screen Reply Reader) + 6 customizable touch macro tiles (`/sdcard/cyd/deck.json`), including **`HOLD TALK`** push-to-talk with live INMP441 VU meter.
  2. **`CARD`** — Muse-pushed 320×240 JPEGs (`display.draw_file` / `display.draw_url`), notification cards (`cyd.notify`), Focus/Pomodoro countdown timer (`cyd.timer`), and **`SD IMG`** offline JPEG gallery (`/sdcard/cyd/images/`).
  3. **`DRAW`** — Lazy-allocated 300×140 touch sketchpad that saves `/sdcard/cyd/sketch.bmp`, uploads to `cyd/sketch.bmp` on your Muse VM, and asks Muse to inspect it.
  4. **`SYS`** — Live heap, microSD free space, LDR bar, backlight/RGB controls, `BEEP` & 3 s `MIC` tests, `ROT 180`, `INVERT`, `CLOCK`, `AVATAR`, and **`CALIB`** (3-point auto-axis touch calibration persisted to NVS).
- **Display & Sensor Tuning**
  - Flicker-free Avatar & Clock right rail (redraws only on minute tick or state change).
  - Configurable `RGB`/`BGR` color order (`cyd.bgr=1` for CYD panels), 180° rotation, and inversion saved to NVS.
  - Front LDR (`GPIO34`) tuned with `ADC_ATTEN_DB_0` + 4× oversampling and LCD edge-bleed compensation (`0..1050 → 100%..0%`).

---

## Hardware Map (ESP32-2432S028R + External Audio)

| Peripheral | Interface / Bus | Pins | Notes |
|---|---|---|---|
| **2.8" 320×240 ILI9341 TFT** | `SPI2_HOST` (40 MHz DMA) | `SCK=14, MOSI=13, MISO=12, CS=15, DC=2` | 8-line DMA stripe buffer (5 KB), RGB/BGR + 180° + invert persisted in NVS |
| **Backlight PWM** | `LEDC0` (5 kHz) | `GPIO21` | Auto-dimmed smoothly by LDR (`GPIO34`) or manual/MQTT override |
| **XPT2046 Resistive Touch** | Bit-bang SPI | `CLK=25, MOSI=32, MISO=39, CS=33, IRQ=36` | 3-point auto-axis calibration wizard saved to NVS |
| **MicroSD Card Vault** | `SPI3_HOST` (VSPI 16 MHz) | `SCK=18, MOSI=23, MISO=19, CS=5` | FAT32 mounted at `/sdcard`; stores `deck.json`, `avatar.jpg`, `poses/`, `chat_log.txt`, `sketch.bmp` |
| **Rear RGB LED Halo** | `LEDC1` (active-low PWM) | `R=4, G=16, B=17` | Follows Muse link state or `led.set` (`solid`, `breathe`, `blink`, `rainbow`, `auto`) |
| **LDR Ambient Light** | `ADC1_CH6` (`0 dB`) | `GPIO34` | LCD bleed-compensated auto-backlight & `sensors.read` / MQTT |
| **Speaker Amp (`SC8002B`)** | `DAC CH1` | `GPIO26` → 2-pin PH1.25 `SPK` | On-demand synth chimes + 8/16-bit PCM WAV streaming from `/sdcard` |
| **INMP441 I2S MEMS Mic** | `I2S_NUM_1` (16 kHz mono) | `SCK=27 (CN1), WS=22 (CN1), SD=35 (P3)` | Push-to-talk voice notes to Muse + live VU meter |
| **BOOT Button** | GPIO | `GPIO0` | Tap to confirm Muse pairing; hold 5 s to factory-reset Wi-Fi & pairing |

### External Speaker + INMP441 Wiring
- **Speaker (Waveshare 2030 8Ω 2W, 2-pin PH1.25):** Plug directly into the CYD's 2-pin 1.25mm speaker header.
- **INMP441 Mic → `CN1` & `P3`** *(follow PCB silkscreen labels, not pigtail wire colors)*:
  - `VDD` → `3.3V` (`CN1`)
  - `GND` & `L/R` → `GND` (`CN1`)
  - `SCK` → `GPIO27` (`CN1`)
  - `WS` → `GPIO22` (`CN1`)
  - `SD` → `GPIO35` (`P3`)
  - Leave `GPIO21` on `P3` **disconnected** (LCD backlight).

---

## Muse Agent Tools Registered (`link.register`)

- `sensors.read` — Ambient light (%), LDR mV, backlight %, microSD status, free heap
- `cyd.notify` — Show notification card + optional chime (`alert`, `reply`, `timer`, `none`)
- `cyd.timer` — Control Focus/Pomodoro timer (`start`, `pause`, `resume`, `reset`, `status`)
- `cyd.deck` — Reprogram the 6 touch macro tiles dynamically (persisted to `/sdcard/cyd/deck.json`)
- `cyd.show_sd_image` — Instantly render a cached baseline JPEG from `/sdcard/...` via ROM TJpgDec
- `cyd.settings` — Read/save persistent NVS settings (`tz`, `clock_idle_s`, `rot180`, `invert`, `bgr`, `volume`)
- `led.set` — Control rear RGB LED halo + LCD brightness
- `audio.tone` / `audio.play` — Play chimes/tones or stream PCM WAV files from `/sdcard`
- `sdcard.list` / `sdcard.sync_from_vm` / `sdcard.upload_to_vm` — Bidirectional microSD ↔ Muse VM vault
- Plus standard SDK `display.draw_file`, `display.draw_url`, `display.show_animation`, `device.health`, `device.guide`

---

## Quick Commands (Windows PowerShell + WSL2)

### Build in WSL2 & Flash to COM3
> **Important:** Always flash CH340 CYD boards at `460800` baud (not `921600`). App-only flashing (`0x20000`) preserves NVS (Wi-Fi, Muse SDK token, pairing, calibration, and MQTT settings).

```powershell
# Fast app-only rebuild & flash (preserves NVS)
.\tools\build_and_flash.ps1 -Port COM3

# Full flash on a brand-new board (bootloader + partition table + phy_init + app)
.\tools\build_and_flash.ps1 -Port COM3 -FullFlash
```

### Pair With Muse
```powershell
# 1. Load your SDK token from gadgets.muse.ai -> Account -> SDK tokens (saved in NVS)
uv run --with pyserial python .\tools\cyd_cli.py set-token mgst_YOUR_TOKEN

# 2. In Muse mobile app: Settings -> Devices -> Developer mode -> Allow community devices
#    Tap "+" -> select MuseGadget-CYD-XXXXXX -> press physical BOOT button when prompted
```

### Avatar, Poses, MQTT & USB MicroSD Control
```powershell
# Quick ~1s revision diff check (only refreshes portrait & 6 poses if updated_ms changed)
uv run --with pyserial python .\tools\cyd_cli.py sync-poses

# Force re-extraction of all 6 poses even if updated_ms matches
uv run --with pyserial python .\tools\cyd_cli.py sync-poses --force

# Switch avatar / pose manually
uv run --with pyserial python .\tools\cyd_cli.py avatar show
uv run --with pyserial python .\tools\cyd_cli.py pose auto

# Configure Home Assistant MQTT Auto-Discovery (saved in NVS)
uv run --with pyserial python .\tools\cyd_cli.py mqtt --host 192.168.1.50 --port 1883 --user ha --password SECRET

# Live telemetry & non-destructive self-test
uv run --with pyserial python .\tools\cyd_cli.py info
uv run --with pyserial python .\tools\cyd_cli.py selftest

# Push files or convert/push images directly to /sdcard over USB
uv run --with pyserial python .\tools\cyd_cli.py sd-push my_deck.json cyd/deck.json
uv run --with pyserial --with pillow python .\tools\cyd_cli.py jpg-push photo.png cyd/images/photo.jpg --show

# Display & touch calibration settings (saved to NVS)
uv run --with pyserial python .\tools\cyd_cli.py bgr 1
uv run --with pyserial python .\tools\cyd_cli.py rot 0
uv run --with pyserial python .\tools\cyd_cli.py cal
uv run --with pyserial python .\tools\cyd_cli.py tz "EST5EDT,M3.2.0,M11.1.0"
```

### Pulling Upstream Meta Muse SDK Updates
```bash
git fetch upstream
git merge upstream/main
```

---

## License, Attribution & Terms

- **License:** Licensed under the **Apache License, Version 2.0** — see [`LICENSE`](LICENSE).
- **Upstream Attribution:** This repository is a derivative work based on Meta's open source [`facebookincubator/muse-gadget-sdk`](https://github.com/facebookincubator/muse-gadget-sdk), `Copyright (c) Meta Platforms, Inc. and affiliates.` See [`NOTICE`](NOTICE) for the full list of modified upstream files, added derivative files, and notices required under Apache-2.0 Section 4.
- **Third-Party Licenses & Exclusions:** All upstream third-party licenses and attributions (including `minimp3`, Material Icons, fonts, codecs, `micro-ecc`, and build-time ESP-IDF components) are preserved in [`README.md#license`](README.md#license) and `esp32/devices/licenses/`. The CYD firmware also uses the ESP32 ROM TJpgDec decoder (`esp32/rom/tjpgd.h`, ChaN / Espressif). Per upstream [`README.md`](README.md), the Apache License 2.0 does not cover the [Jollybot avatar](esp32/avatar).
- **Muse Gadget SDK Terms:** Before flashing or pairing a gadget with Muse, obtain an [SDK token](https://gadgets.muse.ai/settings/sdk-tokens) and review Meta's [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms).
- **Trademarks:** "Meta" and "Muse" are trademarks of Meta Platforms, Inc. This is an independent community/personal hardware customization built on the open source Muse Gadget SDK and is not affiliated with, sponsored by, or endorsed by Meta Platforms, Inc.
