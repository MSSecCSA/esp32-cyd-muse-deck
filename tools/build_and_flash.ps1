param(
    [string]$Port = "COM3",
    [int]$Baud = 460800,
    [string]$WslDistro = "Ubuntu-24.04",
    [string]$IdfExport = "~/esp/esp-idf-v6/export.sh",
    [string]$BuildDir = "~/esp/build-cyd-deck",
    [switch]$FullFlash
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$esp32Win = Join-Path $repoRoot "esp32"
$distWin  = Join-Path $repoRoot "dist"
$esp32Wsl = (wsl -d $WslDistro -- wslpath -a $esp32Win).Trim()
$distWsl  = (wsl -d $WslDistro -- wslpath -a $distWin).Trim()

Write-Host "=== [1/2] Building CYD Desk Command Deck in WSL2 (ESP-IDF v6.0.3) ===" -ForegroundColor Cyan
wsl -d $WslDistro -- bash -lc "set -e; source $IdfExport >/dev/null 2>&1; cd '$esp32Wsl'; idf.py -B $BuildDir -DIDF_TARGET=esp32 -DSDKCONFIG=$BuildDir/sdkconfig -DSDKCONFIG_DEFAULTS='sdkconfig.defaults;devices/sdkconfig.esp32-cyd-deck' build; mkdir -p '$distWsl'; cp $BuildDir/bootloader/bootloader.bin $BuildDir/partition_table/partition-table.bin $BuildDir/phy_init_data.bin $BuildDir/muse-gadget.bin '$distWsl/'"

Write-Host "=== [2/2] Flashing to $Port at $Baud baud ===" -ForegroundColor Cyan
if ($FullFlash) {
    uvx --from esptool esptool --chip esp32 --port $Port --baud $Baud `
        --before default-reset --after hard-reset write-flash `
        --flash-mode dio --flash-size 4MB --flash-freq 80m `
        0x1000  (Join-Path $distWin "bootloader.bin") `
        0x10000 (Join-Path $distWin "partition-table.bin") `
        0x17000 (Join-Path $distWin "phy_init_data.bin") `
        0x20000 (Join-Path $distWin "muse-gadget.bin")
} else {
    uvx --from esptool esptool --chip esp32 --port $Port --baud $Baud `
        --before default-reset --after hard-reset write-flash `
        --flash-mode dio --flash-size 4MB --flash-freq 80m `
        0x20000 (Join-Path $distWin "muse-gadget.bin")
}
