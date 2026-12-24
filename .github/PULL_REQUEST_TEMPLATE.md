## Summary of Changes
<!-- Describe what this PR / Change Request adds or fixes and why. -->

## Related Issue(s)
Closes #

## Hardware & Memory Verification
- [ ] Built cleanly with ESP-IDF v6.0.3 (`idf.py build`)
- [ ] Tested on real ESP32-2432S028R hardware (app-only flash at `0x20000`, `460800` baud)
- [ ] Verified `cyd_cli.py info` free DMA heap remains healthy (`>= 35 KB` with `ws=up`)
- [ ] Verified no secrets, Wi-Fi credentials, SDK tokens, or MQTT passwords are included
- [ ] Added Apache-2.0 headers to new files (and Section 4(b) notice + `NOTICE` entry if modifying upstream SDK files)
- [ ] Ran `cyd_cli.py selftest` (if firmware changed) / `py_compile` (if `tools/` changed)

## Screenshots / Serial Output *(Optional)*
<!-- Attach photos of your CYD screen or telemetry output! -->
