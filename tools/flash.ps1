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

param(
    [string]$Port = "COM3",
    [int]$Baud = 460800,
    [switch]$FullFlash
)

$dist = Join-Path $PSScriptRoot "..\dist"
if ($FullFlash) {
    uvx --from esptool esptool --chip esp32 --port $Port --baud $Baud `
        --before default-reset --after hard-reset write-flash `
        --flash-mode dio --flash-size 4MB --flash-freq 80m `
        0x1000  (Join-Path $dist "bootloader.bin") `
        0x10000 (Join-Path $dist "partition-table.bin") `
        0x17000 (Join-Path $dist "phy_init_data.bin") `
        0x20000 (Join-Path $dist "muse-gadget.bin")
} else {
    uvx --from esptool esptool --chip esp32 --port $Port --baud $Baud `
        --before default-reset --after hard-reset write-flash `
        --flash-mode dio --flash-size 4MB --flash-freq 80m `
        0x20000 (Join-Path $dist "muse-gadget.bin")
}
