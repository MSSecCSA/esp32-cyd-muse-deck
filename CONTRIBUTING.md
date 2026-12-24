<!--
Copyright (c) Meta Platforms, Inc. and affiliates. (Upstream Muse Gadget SDK)
Copyright (c) 2026 Ben Moore (MSSecCSA)

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Modified 2026 by Ben Moore (MSSecCSA): replaced upstream Meta CLA contribution
guide with CYD Desk Command Deck contributor guidelines and checklist.
-->

# Contributing to CYD Desk Command Deck

Thank you for checking out **CYD Desk Command Deck**! Contributions of all kinds — bug fixes, new UI widgets, support for other Cheap Yellow Display hardware variants, Home Assistant integrations, documentation improvements, custom `deck.json` templates, and 3D-printed stand designs — are genuinely appreciated.

---

## Ways to Contribute

1. **Report a Bug:** Use the [Bug Report template](.github/ISSUE_TEMPLATE/bug_report.md) and include your board revision, ESP-IDF version, and the output of `uv run --with pyserial python tools/cyd_cli.py info`.
2. **Suggest a Feature, Hardware Mod, or CR:** Use the [Feature Request template](.github/ISSUE_TEMPLATE/feature_request.md) to pitch new ideas, sensors, panel drivers, or Home Assistant entities.
3. **Submit a Pull Request / Change Request (CR):** Fork the repo, create a descriptive feature branch (`feat/...` or `fix/...`), test on real hardware if touching firmware, and open a PR using the [Pull Request template](.github/PULL_REQUEST_TEMPLATE.md).
4. **Share Community Assets:** Custom `/sdcard/cyd/deck.json` layouts, Home Assistant Lovelace cards, or enclosure STLs are always welcome via Issues or PRs!

---

## Engineering Guidelines (Critical for Zero-PSRAM ESP32!)

The stock **ESP32-2432S028R** has **520 KB SRAM and NO PSRAM**, while running Wi-Fi, BLE provisioning, TLS/Noise WebSocket, ILI9341 DMA, FATFS microSD, and optional MQTT simultaneously. Please keep these constraints front of mind:

- **Guard DMA-Capable SRAM:** Keep at least **35–40 KB free DMA heap** while connected (`ws=up`) so periodic TLS handshakes (24-hour Muse token refresh, avatar identity checks) never hit OOM.
- **No Large Static BSS Buffers:** Prefer streaming from `/sdcard` (like `cyd_jpeg_draw_sd_viewport()`), lazy allocation (like the `DRAW` tab canvas), or on-demand tasks (like `cyd_mqtt.c`).
- **Preserve NVS Compatibility:** Never break existing NVS keys (`cyd_prefs.c`) and always test app-only flashing (`0x20000` at `460800` baud) so users don't lose Wi-Fi, SDK tokens, or touch calibration.
- **Never Commit Secrets:** Do not hardcode Wi-Fi SSIDs, Muse SDK tokens (`mgst_...`), or MQTT credentials in code, configs, or screenshots.
- **Keep Upstream SDK Edits Minimal:** Put CYD-specific code inside `esp32/main/boards/cyd-deck/` whenever possible so pulling updates from `facebookincubator/muse-gadget-sdk` stays clean. If you modify an upstream SDK file, add/update its Apache-2.0 Section 4(b) notice and `NOTICE`.
- **Add Apache-2.0 File Headers:** Include the standard Apache-2.0 license header at the top of any new source, script, or doc file.

---

## Local Build & Test Checklist

Before opening a PR / Change Request:

```powershell
# 1. Clean build in WSL2 & app-only flash (preserves NVS)
.\tools\build_and_flash.ps1 -Port COM3

# 2. Run hardware self-test and check free heap/DMA
uv run --with pyserial python .\tools\cyd_cli.py selftest
uv run --with pyserial python .\tools\cyd_cli.py info

# 3. Verify Python CLI syntax if tools/ was edited
uv run python -m py_compile .\tools\cyd_cli.py .\tools\setup_cyd.py
```

---

## License for Contributions

By submitting a contribution to this repository, you agree that your contributions will be licensed under the **Apache License, Version 2.0** (see [`LICENSE`](LICENSE)), consistent with Apache-2.0 Section 5.
