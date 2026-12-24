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
