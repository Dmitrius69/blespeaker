#Requires -Version 5.1
<#
.SYNOPSIS
    Starts the local STT + TTS + chat proxy for blespeaker.

.DESCRIPTION
    Runs local_ai_server.py from the venv created by setup.ps1 and prints the
    exact ble_speaker.py provision command for the current PC LAN address.

.EXAMPLE
    .\run.ps1
    .\run.ps1 -PrintOnly
    .\run.ps1 -ChatModel "qwen2.5:7b" -ChatUpstream "http://127.0.0.1:11434/v1"
#>
[CmdletBinding()]
param(
    [int]$Port = 8000,
    [string]$LanIp = "",
    [string]$Model = "small",
    [string]$Voice = "ru_RU-irina-medium",
    [string]$ChatUpstream = "http://127.0.0.1:11434/v1",
    [string]$ChatModel = "qwen3.5:4b",
    [switch]$NoStt,
    [switch]$PrintOnly
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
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

    $addr = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object {
            $_.IPAddress -notlike "127.*" -and
            $_.IPAddress -notlike "169.254.*" -and
            $_.IPAddress -notlike "172.19.*"
        } | Select-Object -First 1
    if ($addr) { return $addr.IPAddress }
    return "127.0.0.1"
}

if (-not (Test-Path (Join-Path $Root "models\ggml-$Model.bin"))) {
    $foundModel = Get-ChildItem (Join-Path $Root "models") -Filter "ggml-*.bin" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($foundModel) { $Model = $foundModel.BaseName -replace '^ggml-', '' }
}

if (-not (Test-Path (Join-Path $Root "voices\$Voice.onnx"))) {
    $foundVoice = Get-ChildItem (Join-Path $Root "voices") -Filter "*.onnx" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($foundVoice) { $Voice = $foundVoice.BaseName }
}

$ip = Get-LanAddress $LanIp
$command = @'
python ble_speaker.py provision --key= --stt-url "http://{0}:{1}/v1" --stt-model "{2}" --chat-url "http://{0}:{1}/v1" --chat-model "{3}" --tts-url "http://{0}:{1}/v1" --tts-model "piper-local" --tts-voice "{4}"
'@ -f $ip, $Port, $Model, $ChatModel, $Voice

Write-Host "Local AI server" -ForegroundColor Cyan
Write-Host "  listen : 0.0.0.0:$Port"
Write-Host "  health : http://${ip}:$Port/health"
Write-Host "  STT    : whisper.cpp ggml-$Model.bin"
Write-Host "  TTS    : Piper $Voice"
Write-Host "  chat   : $ChatUpstream ($ChatModel)"
Write-Host ""
Write-Host "Provision the speaker (from the tools directory):" -ForegroundColor Yellow
Write-Host ("    " + $command.Trim())
Write-Host ""

if ($PrintOnly) { return }

if (-not (Test-Path $python)) {
    throw "venv not found; run .\setup.ps1 first"
}

$serverArgs = @(
    (Join-Path $Root "local_ai_server.py"),
    "--port", "$Port",
    "--chat-upstream", $ChatUpstream,
    "--lan-ip", $ip,
    "--voice-model", (Join-Path $Root "voices\$Voice.onnx"),
    "--whisper-model", (Join-Path $Root "models\ggml-$Model.bin")
)
if ($NoStt) { $serverArgs += "--no-stt" }

Write-Host "Starting server (Ctrl+C to stop)..." -ForegroundColor DarkGray
& $python @serverArgs
