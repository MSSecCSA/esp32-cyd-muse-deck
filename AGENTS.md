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

# AGENTS.md — AI Coding Agent Playbook for CYD Desk Command Deck

This file gives AI coding agents (Antigravity, Claude Code, Codex, Cursor, Copilot, Muse Code, etc.) the exact hardware constraints, safe build/flash rules, and real-world troubleshooting lessons for **ESP32-2432S028R ("Cheap Yellow Display" / CYD)** running on the Meta Muse Gadget SDK.

## Non-Negotiable Safety Rules

1. **CH340 Flash Baud Rate = `460800`:** Never flash at `921600` on CYD boards — CH340 USB-UART chips frequently corrupt flash transfers at `921600`.
2. **Preserve NVS (`0x11000`) After First Flash:**
   - First-time install on a blank/stock board: full flash (`0x1000` bootloader, `0x10000` partition table, `0x17000` phy_init, `0x20000` app) via `tools/build_and_flash.ps1 -FullFlash`.
   - Every update after that: **app-only at `0x20000`**. NEVER run `erase-flash` or overwrite NVS unless the user explicitly asks to wipe Wi-Fi, Muse SDK token, pairing, touch calibration, and MQTT credentials.
3. **Never Echo, Log, or Commit Secrets:** Never print or store `mgst_...` SDK tokens, Wi-Fi passwords, or MQTT credentials in files, commits, or logs.
4. **Never Format MicroSD Without Explicit Consent:** Always ask the user before running `tools/cyd_cli.py sd-format` (`sd.format_fat32`).
5. **Respect Zero-PSRAM DMA Memory Budget:** Stock `ESP32-2432S028R` has **520 KB SRAM, NO PSRAM**. Keep `>= 35–40 KB` free DMA heap (`cyd_cli.py info`) while `ws=up` so 24h TLS token refreshes and avatar syncs never OOM. Never add large static BSS buffers; stream from `/sdcard` or allocate on demand.

## Hardware Map & Gotchas

- **MCU:** `ESP32-D0WD-V3`, 4 MB Flash (`--flash-mode dio --flash-freq 80m --flash-size 4MB`), no PSRAM.
- **Display (ILI9341):** `SPI2` (`14/13/12/15/2`), Backlight `GPIO21`. Most CYD panels require `bgr=1` (`tools/cyd_cli.py bgr 1`) or faces render blue-tinted and jeans turn grey.
- **Touch (XPT2046):** Bit-bang SPI (`25/32/39/33/36`). Run `tools/cyd_cli.py cal` (3-point auto-axis calibration) if taps are offset or mirrored.
- **MicroSD (VSPI):** `SPI3` (`18/23/19/5`), FAT32 at `/sdcard`. Stores `/sdcard/cyd/{deck.json,avatar.jpg,avatar_rev.txt,poses_rev.txt,poses/*.jpg,images/,audio/,chat_log.txt,sketch.bmp}`.
- **Rear RGB Halo:** Active-low LEDC (`R=4, G=16, B=17`).
- **Front LDR:** `GPIO34` (`ADC_ATTEN_DB_0`, LCD bleed-compensated `0..1050 → 100%..0%`).
- **Speaker (`SPK` 2-pin PH1.25):** Onboard `SC8002B` amp on `DAC_CHAN_1 (GPIO26)` — driven via zero-DMA **`dac_oneshot` + exact `16,000 Hz` `gptimer` (`1.6 MHz / 100`) IRAM ISR** with a temporary `4 KB` (`256 ms`) ring buffer and 12 ms anti-pop DC ramps (avoid `dac_continuous` on ESP-IDF v6.0.3 ESP32; it stalls with `Get available descriptor timeout`).
- **Spoken TTS & External Physical Button Hooks:**
  - Reply broadcast: emits `@cyd.reply <text>` on serial + publishes `cyd/<id>/reply` on MQTT when Muse finishes replying.
  - LAN HTTP WAV playback: `>cyd.play_url=http://...` (or MQTT `cyd/<id>/audio/set`) fetches plain LAN HTTP WAVs straight to `/sdcard/cyd/audio/tts.wav` (~160 KB/s, 0 TLS RAM) and plays immediately.
  - Remote physical PTT button: `>cyd.ptt=start|stop|toggle` or MQTT `cyd/<id>/ptt/set`.
  - Recommended 2030 speaker vocal EQ (`ffmpeg -ac 1 -ar 16000 -c:a pcm_u8`): `highpass=f=240,equalizer=f=950:t=q:w=1.1:g=-5,equalizer=f=1800:t=q:w=1.4:g=-2,equalizer=f=3200:t=q:w=1.2:g=5.5,deesser=i=0.45:m=0.5:f=0.5:s=o,equalizer=f=6000:t=q:w=1.5:g=-3,lowpass=f=6200,acompressor=threshold=-16dB:ratio=3:attack=5:release=60:makeup=3.5,alimiter=limit=0.88`.
- **INMP441 I2S Mic (`I2S_NUM_1`):** `VDD=3.3V (CN1)`, `GND=GND (CN1)`, `SCK=IO27 (CN1)`, `WS=IO22 (CN1)`, `SD=IO35 (P3)`, `L/R=GND (P3)` *(using `P3`'s GND gives clean 1-to-1 wiring with zero Y-splicing!)*. **NEVER wire `IO21` on `P3`** (LCD backlight). Follow PCB silkscreen labels, not pigtail colors (many JST packs have Yellow=`3.3V` and Red=`IO22` on `CN1`!).
- **Voice Notes (No-PSRAM Safe):** `cyd_audio.c` strips INMP441 startup transient (80 ms) + DC bias (20 Hz HPF) with `+6 dB` (`>> 15`) gain and a soft limiter. `cyd_chat.c` records to `/sdcard/cyd/voice.wav` first (1.5 KB I2S DMA, 0 network RAM), stops the mic to free all I2S DMA, then uploads paced 1 KB base64 chunks so `noise_control.cpp`'s DMA reserve never stalls or drops the Muse WebSocket.
- **BOOT Button (`GPIO0`):** Tap to confirm Muse pairing; hold 5 s to reset Wi-Fi & pairing.

## Known Pairing & Runtime Pitfalls

- **DNS / Firewalla / Pi-hole / AdGuard Block:** If pairing fails with `getaddrinfo("hatch.metaaivm.com")` error (`NXDOMAIN`), the user's LAN firewall/content filter is blocking `hatch.metaaivm.com` for the CYD's IP. Have the user allowlist it.
- **Python Output Buffering:** Use `python -u` when running `tools/cyd_cli.py sync-poses` in piped shells (first full 6-pose sync takes ~3 minutes over 115200 baud; subsequent diff checks take ~1.2 seconds).
- **Build Environment:** Requires **ESP-IDF v6.0.3** (`esp32/` project, `SDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.esp32-cyd-deck"`). On Windows, compile inside WSL2 Ubuntu and flash from Windows via `uvx --from esptool esptool`.

## Fast Verification Commands

```powershell
uv run --with pyserial python tools/cyd_cli.py info
uv run --with pyserial python tools/cyd_cli.py selftest
uv run --with pyserial python tools/cyd_cli.py sync-poses
uv run --with pyserial python tools/cyd_cli.py monitor --seconds 15
```

## License Compliance

This repository is an Apache-2.0 derivative of `facebookincubator/muse-gadget-sdk`. Keep new CYD code under `esp32/main/boards/cyd-deck/` with Apache-2.0 headers; if editing any upstream SDK file, include an Apache-2.0 Section 4(b) modification notice and list it in `NOTICE`.
