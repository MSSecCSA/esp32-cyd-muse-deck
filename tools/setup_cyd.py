#!/usr/bin/env python3
# Copyright (c) 2026 Ben Moore (MSSecCSA)
# Built on Meta's Muse Gadget SDK (https://github.com/facebookincubator/muse-gadget-sdk).
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""
Interactive Onboarding Wizard for the CYD Desk Command Deck.

Guides new users through verifying hardware, formatting/checking microSD,
fixing BGR panel colors, calibrating touch, injecting their Muse SDK token,
pairing with the Muse app, syncing their 6-pose avatar, and optional Home
Assistant MQTT Auto-Discovery setup.

Run with:
  uv run --with pyserial python tools/setup_cyd.py
"""
from __future__ import annotations

import argparse
import getpass
import json
import shutil
import sys
import time
from pathlib import Path

from serial.tools import list_ports

import cyd_cli


def ask_yn(prompt: str, default: bool = True) -> bool:
    hint = "Y/n" if default else "y/N"
    ans = input(f"{prompt} [{hint}]: ").strip().lower()
    if not ans:
        return default
    return ans in ("y", "yes")


def pick_port(requested: str | None) -> str:
    if requested:
        return requested
    ports = list(list_ports.comports())
    if not ports:
        print("ERROR: No serial ports detected. Plug in your CYD with a USB data cable and retry.")
        raise SystemExit(1)
    ch340 = [p for p in ports if "CH340" in (p.description or "").upper() or "1A86" in (p.hwid or "").upper()]
    if len(ch340) == 1:
        print(f"Auto-detected CYD CH340 serial port: {ch340[0].device} ({ch340[0].description})")
        return ch340[0].device
    if len(ports) == 1:
        print(f"Auto-detected serial port: {ports[0].device} ({ports[0].description})")
        return ports[0].device
    print("Available serial ports:")
    for i, p in enumerate(ports, 1):
        print(f"  [{i}] {p.device} - {p.description}")
    choice = input("Select port number (default 1): ").strip()
    idx = int(choice) - 1 if choice.isdigit() else 0
    return ports[max(0, min(idx, len(ports) - 1))].device


def banner(step: int, total: int, title: str) -> None:
    print(f"\n{'=' * 66}")
    print(f"  STEP {step}/{total}: {title}")
    print(f"{'=' * 66}")


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)

    ap = argparse.ArgumentParser(description="Interactive onboarding wizard for CYD Desk Command Deck")
    ap.add_argument("--port", default=None, help="Serial port (auto-detected if omitted)")
    args = ap.parse_args()

    print("\n=== CYD Desk Command Deck — Guided Onboarding Wizard ===")
    print("Before pairing, grab an SDK token from: https://gadgets.muse.ai/settings/sdk-tokens")
    print("and review Meta's Gadget SDK Terms:     https://gadgets.muse.ai/sdk-terms\n")

    port = pick_port(args.port)
    total_steps = 8

    with cyd_cli.open_port(port) as ser:
        # Step 1: Verify board telemetry
        banner(1, total_steps, "Verify Board Telemetry & Firmware")
        ver = cyd_cli.send_cmd(ser, "version", timeout_s=4.0)
        info_lines = cyd_cli.send_cmd(ser, "cyd.info", timeout_s=4.0)
        if not info_lines:
            print("ERROR: CYD did not respond to cyd.info. Confirm firmware is flashed (see ONBOARDING.md).")
            return 1
        print("  Version :", ver[0] if ver else "(unknown)")
        info = json.loads(info_lines[0].split(" ", 1)[1])
        print(f"  Free DMA: {info.get('heap_kb')} KB | BGR={info.get('bgr')} | Calibrated={info.get('cal')}")
        print(f"  MicroSD : mounted={info.get('sd_mounted')} ({info.get('sd_name', 'none')}, {info.get('sd_free_mb', 0)} MB free)")

        # Step 2: MicroSD check / optional format
        banner(2, total_steps, "MicroSD Card Vault")
        if info.get("sd_mounted"):
            print(f"  MicroSD '{info.get('sd_name')}' is already mounted FAT32 ({info.get('sd_free_mb')} MB free).")
        else:
            print("  MicroSD is NOT mounted (missing card, or formatted exFAT/NTFS instead of FAT32).")
            if ask_yn("  Format the inserted MicroSD card to FAT32 in place? (DESTRUCTIVE - wipes card)", default=False):
                confirm = input("  Type FORMAT to confirm wiping the inserted MicroSD card: ").strip()
                if confirm == "FORMAT":
                    for l in cyd_cli.send_cmd(ser, "sd.format_fat32", timeout_s=25.0):
                        print(" ", l)
                else:
                    print("  Skipped formatting.")

        # Step 3: Display BGR order & Timezone
        banner(3, total_steps, "Display Color Order (BGR) & Timezone")
        if not info.get("bgr"):
            if ask_yn("  Enable BGR panel order (recommended for CYD ILI9341 so colors aren't blue-tinted)?", default=True):
                for l in cyd_cli.send_cmd(ser, "cyd.bgr=1"):
                    print(" ", l)
        else:
            print("  BGR color order is already enabled.")

        cur_tz = info.get("tz", "EST5EDT,M3.2.0,M11.1.0")
        print(f"  Current POSIX timezone: {cur_tz}")
        print("  Examples: EST5EDT,M3.2.0,M11.1.0 (US East) | CST6CDT,M3.2.0,M11.1.0 (US Central) | PST8PDT,M3.2.0,M11.1.0 (US West) | UTC0")
        new_tz = input("  Enter new POSIX TZ (or press Enter to keep current): ").strip()
        if new_tz:
            for l in cyd_cli.send_cmd(ser, f"cyd.tz={new_tz}"):
                print(" ", l)

        # Step 4: 3-Point Touch Calibration
        banner(4, total_steps, "3-Point Touch Screen Calibration")
        cal_default = not bool(info.get("cal"))
        if ask_yn("  Launch the 3-point touch calibration wizard on the CYD screen now?", default=cal_default):
            for l in cyd_cli.send_cmd(ser, "cyd.cal"):
                print(" ", l)
            input("  Tap each of the 3 crosshairs on your CYD screen, then press Enter here when done...")

        # Step 5: Muse SDK Token
        banner(5, total_steps, "Inject Meta Muse SDK Token")
        if ask_yn("  Set or update your Muse SDK token (mgst_...) in NVS?", default=True):
            tok = getpass.getpass("  Paste SDK token (hidden input, starts with mgst_): ").strip()
            if tok:
                for l in cyd_cli.send_cmd(ser, f"sdk_token={tok}", timeout_s=5.0):
                    print(" ", l)
            else:
                print("  Empty input — skipped.")

        # Step 6: Pair in Muse Mobile App
        banner(6, total_steps, "Pair With the Muse Mobile App")
        print("  If your CYD is not paired yet:")
        print("    1. Open the Muse app -> Settings -> Devices -> Developer mode -> Allow community devices")
        print("    2. Tap '+' -> choose 'MuseGadget-CYD-XXXXXX' -> enter 2.4 GHz Wi-Fi credentials")
        print("    3. Tap the physical BOOT button on the back of the CYD when prompted")
        print("    4. Tip: If your firewall/DNS filter blocks hatch.metaaivm.com, allowlist it.")
        input("  Press Enter once your CYD shows connected (green status / Muse link up)...")

        # Step 7: Sync Muse Avatar & 6 Poses
        banner(7, total_steps, "Sync Live Muse Avatar & 6 Video-Variant Poses")
        if shutil.which("ffmpeg"):
            if ask_yn("  Check Muse updated_ms and sync your avatar portrait + 6 poses to microSD?", default=True):
                cache_dir = Path(__file__).resolve().parent.parent / "cache" / "poses"
                cyd_cli.sync_poses(ser, cache_dir, seek_s=0.8, force=False)
        else:
            print("  ffmpeg was not found on PATH — syncing still portrait only over Wi-Fi.")
            print("  Install ffmpeg later and run: uv run --with pyserial python tools/cyd_cli.py sync-poses")
            for l in cyd_cli.send_cmd(ser, "cyd.avatar=sync"):
                print(" ", l)

        # Step 8: Optional Home Assistant MQTT Auto-Discovery
        banner(8, total_steps, "Optional Home Assistant MQTT Auto-Discovery")
        if ask_yn("  Configure a local Home Assistant MQTT broker (auto-discovers 11 entities)?", default=False):
            host = input("  MQTT broker IP / hostname (e.g. 192.168.1.50): ").strip()
            if host:
                port_s = input("  MQTT port [1883]: ").strip() or "1883"
                user = input("  MQTT username (leave blank if anonymous): ").strip()
                pw = getpass.getpass("  MQTT password (hidden, leave blank if none): ") if user else ""
                for l in cyd_cli.send_cmd(ser, f"cyd.mqtt={host},{port_s},{user},{pw}"):
                    print(" ", l)
                time.sleep(1.5)
                for l in cyd_cli.send_cmd(ser, "cyd.mqtt?"):
                    print(" ", l)

        # Final status summary
        print("\n=== Onboarding Complete! ===")
        for l in cyd_cli.send_cmd(ser, "cyd.info"):
            print(" ", l)
        print("\nUseful next commands:")
        print("  uv run --with pyserial python tools/cyd_cli.py selftest")
        print("  uv run --with pyserial python tools/cyd_cli.py sync-poses")
        print("  uv run --with pyserial python tools/cyd_cli.py monitor")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
