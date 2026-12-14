#Requires -Version 5.1
<#
.SYNOPSIS
    Points an AtomS3R Voice Pyramid at the local AI server over BLE.

.DESCRIPTION
    Writes STT/chat/TTS URLs, model names and voice into the device NVS using
    tools/ble_speaker.py provision. Wi-Fi credentials are optional: pass them
    only when the speaker is not connected to Wi-Fi yet.

    The local server must be reachable from the speaker's Wi-Fi network.
    Start it with .\run.ps1 first.

.EXAMPLE
    .\provision.ps1
    .\provision.ps1 -Ssid "MyWiFi" -Password "secret"
    .\provision.ps1 -Device Pyramid -ChatModel "qwen2.5:7b"
#>
[CmdletBinding()]
param(
    [int]$Port = 8000,
    [string]$LanIp = "",
    [string]$Model = "small",
    [string]$Voice = "ru_RU-irina-medium",
    [string]$ChatModel = "qwen3.5:4b",
    [string]$Ssid = "",
    [string]$Password = "",
    [string]$Device = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Tools = Split-Path -Parent $Root
$python = Join-Path $Root ".venv\Scripts\python.exe"

function Get-LanAddress {
    param([string]$Override)
    if ($Override) { return $Override }

    $skip = "(?i)xray|vpn|wireguard|tap|tun|vmware|virtualbox|loopback|wsl|docker|vethernet"
    $routes = Get-NetRoute -DestinationPrefix "0.0.0.0/0" -ErrorAction SilentlyContinue |
        Sort-Object RouteMetric
    foreach ($route in $routes) {
        $iface = Get-NetAdapter -InterfaceIndex $route.ifIndex -ErrorAction SilentlyContinue
        if ($iface -and $iface.Name -match $skip) { continue }
        $addr = Get-NetIPAddress -InterfaceIndex $route.ifIndex -AddressFamily IPv4 `
            -ErrorAction SilentlyContinue |
            Where-Object { $_.IPAddress -notlike "127.*" -and $_.IPAddress -notlike "169.254.*" } |
            Select-Object -First 1
        if ($addr) { return $addr.IPAddress }
    }
    return "127.0.0.1"
}

if (-not (Test-Path $python)) {
    throw "venv not found; run .\setup.ps1 first"
}

& $python -c "import bleak" 2>$null
if ($LASTEXITCODE -ne 0) {
    Write-Host "Installing BLE requirements..." -ForegroundColor Cyan
    if (Get-Command uv -ErrorAction SilentlyContinue) {
        & uv pip install --python $python -r (Join-Path $Tools "requirements.txt")
    }
    else {
        & $python -m pip install -r (Join-Path $Tools "requirements.txt")
    }
    if ($LASTEXITCODE -ne 0) { throw "failed to install tools/requirements.txt" }
}

$ip = Get-LanAddress $LanIp
$url = "http://${ip}:$Port/v1"
$provisionArgs = @(
    (Join-Path $Tools "ble_speaker.py")
)
if ($Device) { $provisionArgs += @("--device", $Device) }
$provisionArgs += @(
    "provision",
    "--key=",
    "--stt-url", $url, "--stt-model", $Model,
    "--chat-url", $url, "--chat-model", $ChatModel,
    "--tts-url", $url, "--tts-model", "piper-local",
    "--tts-voice", $Voice
)
if ($Ssid) {
    $provisionArgs += @("--ssid", $Ssid)
    if ($Password) { $provisionArgs += @("--pass", $Password) }
}

Write-Host "Provisioning $url ..." -ForegroundColor Cyan
& $python @provisionArgs
if ($LASTEXITCODE -ne 0) { throw "provisioning failed" }
Write-Host "Done. Tap a sensor on the pyramid to test." -ForegroundColor Green
