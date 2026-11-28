# Copy the current PlatformIO build into web/flash and refresh the
# manifest the converter shows next to the Flash button.
# Run after every firmware build:   .\sync-firmware.ps1

$ErrorActionPreference = "Stop"

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$src  = Join-Path $here "..\firmware\.pio\build\esp32-s3-devkitc-1"
$dst  = Join-Path $here "flash"

if (-not (Test-Path $src)) {
    throw "Build folder not found: $src  (run 'pio run' in firmware/ first)"
}

New-Item -ItemType Directory -Force -Path $dst | Out-Null

$names = @("bootloader.bin", "partitions.bin", "firmware.bin")
foreach ($n in $names) {
    $from = Join-Path $src $n
    if (-not (Test-Path $from)) { throw "Missing build artifact: $from" }
    Copy-Item $from (Join-Path $dst $n) -Force
}

# 8 KB of 0xFF at 0xe000: keeps otadata invalid so the bootloader always
# starts app0, even on a board that previously had two OTA slots.
$ota = Join-Path $dst "otadata.bin"
if (-not (Test-Path $ota) -or (Get-Item $ota).Length -ne 8192) {
    $blank = New-Object byte[] 8192
    for ($i = 0; $i -lt $blank.Length; $i++) { $blank[$i] = 0xFF }
    [System.IO.File]::WriteAllBytes($ota, $blank)
}
$allNames = @("bootloader.bin", "partitions.bin", "otadata.bin", "firmware.bin")

$cfg = Get-Content (Join-Path $here "..\firmware\include\app_config.h") -Raw
$version = "1.2.1"
if ($cfg -match '#define\s+APP_VERSION\s+"([^"]+)"') { $version = $Matches[1] }
$appName = "MX Player"
if ($cfg -match '#define\s+APP_NAME\s+"([^"]+)"') { $appName = $Matches[1] }

$files = foreach ($n in $allNames) {
    $p = Join-Path $dst $n
    [ordered]@{
        name = $n
        size = (Get-Item $p).Length
        md5  = (Get-FileHash $p -Algorithm MD5).Hash.ToLower()
    }
}

$manifest = [ordered]@{
    app     = $appName
    version = $version
    built   = (Get-Date -Format "yyyy-MM-dd HH:mm")
    files   = @($files)
}

$json = $manifest | ConvertTo-Json -Depth 4
[System.IO.File]::WriteAllText((Join-Path $dst "manifest.json"), $json, (New-Object System.Text.UTF8Encoding($false)))

$total = 0
foreach ($f in $files) { $total += $f.size }
"Synced $appName $version - {0:N0} KB total" -f ($total / 1KB)
Get-ChildItem $dst | Select-Object Name, Length | Format-Table -AutoSize
