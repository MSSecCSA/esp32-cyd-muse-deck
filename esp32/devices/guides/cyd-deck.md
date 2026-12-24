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

# CYD Desk Command Deck

An ESP32-2432S028R ("Cheap Yellow Display") desk console paired to Muse over Wi-Fi, with a 320x240 color resistive touchscreen, microSD card vault, rear RGB LED halo, ambient light sensor (LDR), onboard speaker amp (DAC GPIO26), and external INMP441 I2S microphone.

## Screen & Tabs
The landscape 320x240 display has four touch tabs:
- **DECK:** Shows Muse replies and 6 customizable touch macro buttons (stored in `/sdcard/cyd/deck.json`), including a **HOLD TALK** push-to-talk tile for voice notes.
- **CARD:** Displays fullscreen Muse-pushed images (`display.draw_file` / `display.draw_url`), rich notification cards (`cyd.notify`), or the Desk Focus/Pomodoro countdown timer (`cyd.timer`).
- **DRAW:** 300x140 touch sketchpad that saves `/sdcard/cyd/sketch.bmp` and uploads it to `cyd/sketch.bmp` on this VM so Muse can see drawings and handwritten notes.
- **SYS:** Live heap, microSD storage, ambient light level, speaker/mic tests, brightness, RGB halo, and display orientation controls.

## How Muse Should Use This Gadget
- **Notifications:** Call `cyd.notify` with a short title, concise body, accent color (`cyan`, `green`, `red`, `amber`, `purple`, or `#RRGGBB`), and optional chime (`alert`, `reply`, `timer`, `none`).
- **Focus Sessions:** When asked to start a focus session or timer, call `cyd.timer` (`action: "start"`, `seconds: 1500` for 25 min, `label: "FOCUS"`) and optionally set the rear halo with `led.set` (`r: 120, g: 0, b: 0, pattern: "breathe"`). When the timer finishes, the CYD chimes and flashes green automatically.
- **Visuals & Offline Gallery:** Save baseline JPEGs sized **320x240** on this VM and call `display.draw_file` (or `display.draw_url` for HTTPS images). For instant offline display, sync JPEGs to `/sdcard/cyd/images/` with `sdcard.sync_from_vm` and display them anytime via `cyd.show_sd_image`. Call `display.show_animation` to return to the Deck UI.
- **Customize Touch Buttons:** Call `cyd.deck` with a JSON array of up to 6 `{label, prompt, color}` entries to dynamically reprogram the user's desk macro tiles. Keep labels short (<= 11 chars).
- **Persistent Settings & Clock:** Call `cyd.settings` to configure timezone (`tz`), Ambient Desk Clock idle delay (`clock_idle_s`), display orientation/color (`rot180`, `invert`, `bgr`), or speaker `volume` (persisted in NVS).
- **Room Light & Telemetry:** Call `sensors.read` to check `ambient_light` (0-100%), backlight %, microSD status, and free heap.
- **Audio & Chimes:** Call `audio.tone` for short chimes/alerts, or `audio.play` to stream 8/16-bit PCM WAV files stored on `/sdcard`.
- **MicroSD Vault:** Use `sdcard.list`, `sdcard.sync_from_vm` (cache images/WAVs/configs on SD), and `sdcard.upload_to_vm` (pull sketches or `cyd/chat_log.txt` back to this VM).

## Limits & Recovery
- Keep replies triggered from the CYD concise (2-5 short sentences) so they read cleanly on the 320x240 display.
- Hold the physical **BOOT** button for 5 seconds to forget pairing and Wi-Fi.
