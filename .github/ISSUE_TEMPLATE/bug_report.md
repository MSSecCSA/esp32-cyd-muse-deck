---
name: Bug Report
about: Report a firmware crash, UI glitch, hardware quirk, or CLI issue on your CYD
title: "[Bug]: "
labels: bug
---

## Describe the Bug
A clear and concise description of what happened vs. what you expected.

## Hardware & Environment
- **CYD Board Revision:** (e.g. ESP32-2432S028R single-USB / dual-USB / ST7789 / ILI9341)
- **External Add-Ons Attached:** (e.g. MicroSD card, Waveshare 2030 speaker, INMP441 mic, none)
- **Host OS & ESP-IDF Version:** (e.g. Windows 11 + WSL2 Ubuntu 24.04, ESP-IDF v6.0.3)
- **Home Assistant MQTT Enabled?** Yes / No

## Live Device Telemetry
Paste the output of `uv run --with pyserial python tools/cyd_cli.py info` (redact any personal info):
```json
```

## Steps to Reproduce
1.
2.
3.

## Serial Logs / Screenshots
Paste relevant lines from `uv run --with pyserial python tools/cyd_cli.py monitor` (never include SDK tokens or passwords!).
