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

# CYD Desk Command Deck — Onboarding & Setup Guide

Go from a stock **$12 ESP32-2432S028R ("Cheap Yellow Display")** out of the box to a fully paired **Meta Muse AI Companion** with live 6-pose avatar, calibrated touchscreen, microSD vault, and optional Home Assistant MQTT Auto-Discovery in ~15 minutes.

> [!TIP]
> **Using an AI coding agent** (Antigravity, Claude Code, Codex, Cursor, Copilot, Muse Code)? Grab the copy-paste **[10x AI Agent Setup Prompt](README.md#-using-an-ai-coding-agent-10x-setup-prompt)** from `README.md` — it pairs with [`AGENTS.md`](AGENTS.md) so your agent follows every CYD safety rule and walks you through setup automatically.

---

## Step 0 — What You Need

### Required Hardware
- **ESP32-2432S028R ("CYD")** — 2.8" ILI9341 320×240 TFT + XPT2046 resistive touch + onboard RGB LED + front LDR + microSD slot + CH340 USB-serial.
- **USB Data Cable** (many cheap Micro-USB cables are power-only — verify a COM/ttyUSB port appears when plugged in).
- **MicroSD Card** (FAT32; 4 GB–512 GB tested — can be formatted to FAT32 right inside the CYD without pulling the card!).
- **Meta Muse Account + Mobile App** (iOS/Android) + an **SDK Token** (`mgst_...`) from [gadgets.muse.ai/settings/sdk-tokens](https://gadgets.muse.ai/settings/sdk-tokens).
  > Before flashing or pairing, review Meta's [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms).

### Required Software (Host PC)
| Tool | Why | Install |
|---|---|---|
| **ESP-IDF v6.0.3** | Compiles the ESP32 firmware (WSL2 Ubuntu 24.04 on Windows, or native Linux/macOS) | [Espressif ESP-IDF Guide](https://docs.espressif.com/projects/esp-idf/en/v6.0.3/esp32/get-started/) |
| **`uv`** | Runs Python CLI & `esptool` with zero global `pip` mess | `winget install astral-sh.uv` or `curl -LsSf https://astral.sh/uv/install.sh \| sh` |
| **`ffmpeg`** *(optional, for 6-pose avatar)* | Extracts crisp `240×240` baseline JPEGs from Muse's 6 pose video clips | `winget install Gyan.FFmpeg` / `brew install ffmpeg` / `apt install ffmpeg` |
| **CH340 USB Driver** *(Windows)* | Exposes CYD as `COM3` (or similar) | Auto-installed by Windows Update or WCH CH341SER driver |

---

## Step 1 — Clone, Build & Full Flash

> [!IMPORTANT]
> **CH340 Baud Rate:** Always flash CYD boards at **`460800` baud** (not `921600`, which corrupts CH340 transfers on many CYD revisions).

### Windows (PowerShell + WSL2 Ubuntu-24.04)
```powershell
git clone https://github.com/MSSecCSA/esp32-cyd-muse-deck.git
cd esp32-cyd-muse-deck

# First-time FULL flash (bootloader + partition table + phy_init + app)
.\tools\build_and_flash.ps1 -Port COM3 -FullFlash
```

### Linux / macOS
```bash
git clone https://github.com/MSSecCSA/esp32-cyd-muse-deck.git
cd esp32-cyd-muse-deck/esp32
source ~/esp/esp-idf-v6/export.sh

idf.py -B ~/esp/build-cyd-deck -DIDF_TARGET=esp32 \
  -DSDKCONFIG=~/esp/build-cyd-deck/sdkconfig \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.esp32-cyd-deck" \
  build

idf.py -B ~/esp/build-cyd-deck -p /dev/ttyUSB0 -b 460800 flash
```

> [!TIP]
> **Future Updates:** Once flashed the first time, run `.\tools\build_and_flash.ps1 -Port COM3` **without `-FullFlash`** (app-only at `0x20000`). That keeps your NVS partition intact so you **never** lose your Wi-Fi credentials, Muse SDK token, pairing, touch calibration, or MQTT config!

---

## Step 2 — Run the Interactive Onboarding Wizard

With the CYD plugged into USB and booted, run the guided onboarding script:

```powershell
uv run --with pyserial python .\tools\setup_cyd.py
# Or specify your port explicitly:
uv run --with pyserial python .\tools\setup_cyd.py --port COM3
```

The wizard walks you step-by-step through every configuration stage (and lets you skip anything already done):

1. **Board Telemetry Check** — Confirms serial link, firmware version, free heap/DMA, and microSD mount status.
2. **MicroSD Card Setup** — Detects if your inserted card is mounted FAT32. If it's exFAT/unformatted, offers an explicit-confirmation in-place FAT32 format (`sd.format_fat32`) without removing the card!
3. **Display Color & Timezone** — Sets `BGR` color order (`bgr=1`, standard on CYD ILI9341 panels so faces don't turn blue!) and your POSIX timezone (e.g. `EST5EDT,M3.2.0,M11.1.0`) for the live clock.
4. **3-Point Touch Calibration** — Launches the on-screen 3-target calibration wizard (`cal`) and saves auto-detected X/Y inversion & axis swap to NVS.
5. **Muse SDK Token Injection** — Securely writes your `mgst_...` token into NVS over USB (`sdk_token=...`).
6. **Muse App Pairing** — Guides you to open the Muse mobile app:
   - **Settings → Devices → Developer mode → Enable "Allow community devices"**
   - Tap **`+`** → select **`MuseGadget-CYD-XXXXXX`** → enter your 2.4 GHz Wi-Fi credentials
   - Tap the physical **`BOOT`** button on the back of the CYD when prompted!
7. **Live Avatar & 6-Pose Sync** — Checks `updated_ms` via your paired CYD and extracts all 6 Muse poses (`idle`, `waking`, `working`, `making_something`, `waiting_for_subagents`, `milestone_level_up`) onto `/sdcard/cyd/poses/`.
8. **Optional Home Assistant MQTT Auto-Discovery** — Prompts for your Mosquitto/MQTT broker IP, port, and credentials (saved in NVS), immediately creating 11 native entities in Home Assistant!
9. **Hardware Self-Test** — Cycles RGB halo, tabs, notification card, and verifies heap stability.

---

## Step 3 — Manual Step-by-Step Commands (If You Prefer CLI Over the Wizard)

```powershell
# 1. Verify board is alive
uv run --with pyserial python .\tools\cyd_cli.py info

# 2. Fix CYD panel BGR color order & set timezone (saved to NVS)
uv run --with pyserial python .\tools\cyd_cli.py bgr 1
uv run --with pyserial python .\tools\cyd_cli.py tz "EST5EDT,M3.2.0,M11.1.0"

# 3. Launch 3-point touch calibration on the CYD screen
uv run --with pyserial python .\tools\cyd_cli.py cal

# 4. Inject your Muse SDK token (from gadgets.muse.ai -> Settings -> SDK tokens)
uv run --with pyserial python .\tools\cyd_cli.py set-token mgst_YOUR_TOKEN_HERE

# 5. Pair via Muse mobile app (Allow community devices -> + -> tap BOOT button)

# 6. Sync Muse Avatar portrait + all 6 poses (requires ffmpeg on PATH)
uv run --with pyserial python .\tools\cyd_cli.py sync-poses

# 7. (Optional) Connect to Home Assistant MQTT Broker
uv run --with pyserial python .\tools\cyd_cli.py mqtt --host 192.168.1.50 --port 1883 --user ha --password SECRET
```

---

## Step 4 — Optional Audio Add-On Hardware (Speaker + Mic)

Want voice notes (**HOLD TALK** push-to-talk), notification chimes, and Focus Timer alarms?

![CYD Expansion Wiring](docs/images/wiring-diagram.svg)

1. **Speaker (Plug-and-Play):** Plug a **Waveshare 2030 Cavity Speaker (Type B, 8Ω 2W, 2-pin PH1.25)** directly into the CYD's 2-pin `SPK` header (driven by the onboard SC8002B amp on `GPIO26`).
   - Test from USB: `uv run --with pyserial python .\tools\cyd_cli.py beep`
2. **INMP441 I2S MEMS Microphone (1-to-1 Wiring, Zero Y-Splicing):** Connect using **two 4-pin JST MX 1.25mm** pigtails to `CN1` and `P3` *(follow PCB silkscreen labels — pigtail wire colors vary; many packs put Yellow on `3.3V` and Red on `IO22`!)*:
   - **`CN1` → INMP441:** `3.3V` → `VDD`, `GND` → `GND`, `IO27` → `SCK`, `IO22` → `WS`
   - **`P3` → INMP441:** `IO35` → `SD`, `GND` → `L/R` *(uses `P3`'s spare `GND` to tie Left channel with no Y-splice!)*
   - **Important:** Tape off or isolate **`IO21`** (LCD backlight!) and the unused **`IO22`** wire on `P3` so they cannot short.
   - **Test:** Open **`SYS`** → tap **`MIC`** (6 s live VU bar test), then on **`DECK`** tap **`HOLD TALK`** once (turns red **`STOP & SEND`** for hands-free recording up to 20 s to `/sdcard/cyd/voice.wav`), speak a full sentence, and tap **`STOP & SEND`** to send to Muse!

---

## Step 5 — Keeping Your Muse Poses Fresh

- **Portrait (`avatar.jpg`):** Automatically refreshes over Wi-Fi every **30 minutes** whenever your Muse's `updated_ms` changes. If your Muse changes outfits, the CYD automatically prefers the fresh portrait over stale poses until you refresh poses.
- **6 Poses (`/sdcard/cyd/poses/`):** Run this ~1-second diff check anytime (or schedule it once a day via Windows Task Scheduler / cron):
  ```powershell
  uv run --with pyserial python .\tools\cyd_cli.py sync-poses
  ```
  If nothing changed, it exits in ~1 second. If `updated_ms` changed, it extracts and uploads all 6 new poses automatically.

---

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| Flash fails or boot-loops after flashing | CH340 corrupts at `921600` baud | Always pass `-b 460800` (default in `build_and_flash.ps1`) |
| Avatar skin looks blue / jeans look grey | CYD panel expects `BGR` byte order | Run `cyd_cli.py bgr 1` (saved to NVS) |
| Muse app says "No devices found" or fails DNS | Ad blocker / firewall (`Firewalla`, `Pi-hole`, `AdGuard`) blocking `hatch.metaaivm.com` | Allowlist `hatch.metaaivm.com` (and disable Safe Search / Content Filtering for the CYD's IP if needed) |
| Touch registers mirrored or offset | Panel touch axis variation across CYD vendors | Tap **`SYS` → `CALIB`** (or run `cyd_cli.py cal`) and tap the 3 crosshairs cleanly |
| MicroSD not detected | Card formatted exFAT/NTFS or loose seating | Reseat card; run `cyd_cli.py sd-info`, and `cyd_cli.py sd-format` if you want to format it FAT32 in place |
| Need to switch Wi-Fi or re-pair | Existing Wi-Fi/pairing stored in NVS | Hold physical **`BOOT`** button (`GPIO0`) for **5 seconds** to factory-reset Wi-Fi & pairing |
