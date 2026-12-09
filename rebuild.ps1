# Build and flash LAN Sentinel.
# Usage:
#   .\rebuild.ps1 -Port COM3            build + upload
#   .\rebuild.ps1 -BuildOnly            build only
#
# arduino-cli lookup order: -CliPath / arduino-cli on PATH / .tools\arduino-cli\arduino-cli.exe
# Requires ESP32 Arduino Core 2.0.x:  arduino-cli core install esp32:esp32@2.0.17

param(
    [string]$Port,
    [switch]$BuildOnly,
    [string]$CliPath
)

$ErrorActionPreference = "Stop"
$root   = Split-Path -Parent $MyInvocation.MyCommand.Path
$sketch = Join-Path $root "lan_sentinel"
$build  = Join-Path $root "build"

$fqbn = "esp32:esp32:esp32c3:CDCOnBoot=cdc,FlashMode=dio,FlashFreq=80,FlashSize=4M,PartitionScheme=huge_app,DebugLevel=none"

$cli = $CliPath
if (-not $cli) {
    $cmd = Get-Command arduino-cli -ErrorAction SilentlyContinue
    if ($cmd) { $cli = $cmd.Source }
}
if (-not $cli) {
    $local = Join-Path $root ".tools\arduino-cli\arduino-cli.exe"
    if (Test-Path $local) { $cli = $local }
}
if (-not $cli -or -not (Test-Path $cli)) {
    throw "arduino-cli not found. Install it, put it on PATH, or pass -CliPath <path>."
}

Write-Host "==> Build" -ForegroundColor Cyan
& $cli compile --fqbn $fqbn --build-path $build $sketch
if ($LASTEXITCODE -ne 0) { throw "Build failed" }

$bin = Join-Path $build "lan_sentinel.ino.bin"
Copy-Item $bin (Join-Path $root "lan_sentinel_firmware.bin") -Force

if ($BuildOnly) {
    Write-Host "==> Build only. Firmware: lan_sentinel_firmware.bin" -ForegroundColor Green
    exit 0
}

if (-not $Port) {
    $ports = @(& $cli board list --format json | ConvertFrom-Json).detected_ports
    if ($ports.Count -gt 0) { $Port = $ports[0].port.address }
}
if (-not $Port) { throw "No serial port given and none detected. Use -Port COM3" }

Write-Host "==> Upload to $Port" -ForegroundColor Cyan
& $cli upload -p $Port --fqbn $fqbn --input-dir $build $sketch
if ($LASTEXITCODE -ne 0) { throw "Upload failed" }

Write-Host "==> Done. Serial log at 115200 baud" -ForegroundColor Green
