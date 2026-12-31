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
<#
.SYNOPSIS
    Silent Task Scheduler runner for the CYD Desk Hourly Announcer (8 AM - 9 PM).
    Logs output cleanly to cache/announcer.log without popping up a console window.
#>
param(
    [string]$Zip = "41007",
    [string]$Port = "COM3",
    [int]$StartHour = 8,
    [int]$EndHour = 21
)

$ErrorActionPreference = "Continue"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot  = (Resolve-Path (Join-Path $scriptDir "..")).Path
$cacheDir  = Join-Path $repoRoot "cache"
$logFile   = Join-Path $cacheDir "announcer.log"
New-Item -ItemType Directory -Force -Path $cacheDir | Out-Null

# Keep log file tidy (rotate if > 200 KB)
if ((Test-Path $logFile) -and ((Get-Item $logFile).Length -gt 204800)) {
    Move-Item -Force $logFile "$logFile.old"
}

$ts = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
"--- [$ts] CYD Hourly Announcer ---" | Out-File -FilePath $logFile -Append -Encoding utf8

# Skip cleanly if CYD USB port isn't plugged in
$ports = [System.IO.Ports.SerialPort]::GetPortNames()
if ($ports -notcontains $Port) {
    "[$ts] $Port not connected; skipping." | Out-File -FilePath $logFile -Append -Encoding utf8
    exit 0
}

$announcer = Join-Path $scriptDir "cyd_announcer.py"
$uvExe = (Get-Command uv -ErrorAction SilentlyContinue).Source
if (-not $uvExe) {
    $uvExe = Join-Path $env:USERPROFILE ".local\bin\uv.exe"
}

& $uvExe run --quiet --with pyserial --with edge-tts python -u $announcer `
    --now --respect-hours --zip $Zip --port $Port `
    --start-hour $StartHour --end-hour $EndHour 2>&1 |
    ForEach-Object { $_.ToString() } |
    Out-File -FilePath $logFile -Append -Encoding utf8
exit $LASTEXITCODE
