#Requires -Version 5.1
<#
.SYNOPSIS
    Downloads and prepares a fully local STT + TTS stack for blespeaker.

.DESCRIPTION
    Installs into tools/local_ai/:
      whisper/   whisper.cpp Windows build (whisper-server + whisper-cli)
      models/    ggml-<model>.bin
      voices/    Piper Russian voice (.onnx + .json)
      .venv/     Python 3.14 venv with piper-tts (onnxruntime)

    No Docker, no cloud, no API key. After setup run .\run.ps1.

.PARAMETER Model
    Whisper model: tiny, base, small (default), medium, large-v3.

.PARAMETER Voice
    Piper voice id, default ru_RU-irina-medium.
    Also available: ru_RU-dmitri-medium, ru_RU-denis-medium.

.PARAMETER Port
    LAN port that local_ai_server.py will listen on (default 8000).

.PARAMETER LanIp
    Override the PC IP printed in the provisioning command.

.PARAMETER OpenFirewall
    Add an inbound Windows Firewall rule for the port (needs Administrator).

.EXAMPLE
    .\setup.ps1
    .\setup.ps1 -Model medium -Voice ru_RU-dmitri-medium -OpenFirewall
#>
[CmdletBinding()]
param(
    [ValidateSet("tiny", "base", "small", "medium", "large-v3")]
    [string]$Model = "small",
    [string]$Voice = "ru_RU-irina-medium",
    [int]$Port = 8000,
    [string]$LanIp = "",
    [switch]$Force,
    [switch]$OpenFirewall
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Download = Join-Path $Root "download"
$WhisperRelease = "b5907"
$PiperVersion = "1.9.1"

New-Item -ItemType Directory -Force -Path $Download,
    (Join-Path $Root "models"),
    (Join-Path $Root "voices") | Out-Null

function Write-Step([string]$Text) {
    Write-Host ""
    Write-Host "==> $Text" -ForegroundColor Cyan
}

function Get-RemoteFile([string]$Url, [string]$Destination) {
    if ((Test-Path $Destination) -and -not $Force -and (Get-Item $Destination).Length -gt 0) {
        Write-Host "    already present: $(Split-Path -Leaf $Destination)"
        return
    }
    Write-Host "    download: $Url"
    $tmp = "$Destination.part"
    if (Get-Command curl.exe -ErrorAction SilentlyContinue) {
        & curl.exe -L --fail --retry 3 --silent --show-error -o $tmp $Url
        if ($LASTEXITCODE -ne 0) { throw "curl failed with exit code $LASTEXITCODE" }
    }
    else {
        Invoke-WebRequest -Uri $Url -OutFile $tmp -UseBasicParsing
    }
    Move-Item -Force $tmp $Destination
}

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

# ---------------------------------------------------------------------------
#  whisper.cpp
# ---------------------------------------------------------------------------
Write-Step "whisper.cpp ($WhisperRelease)"
$whisperZip = Join-Path $Download "whisper-bin-x64.zip"
Get-RemoteFile "https://github.com/ggml-org/whisper.cpp/releases/download/$WhisperRelease/whisper-bin-x64.zip" $whisperZip

$whisperExe = Join-Path $Root "whisper\Release\whisper-server.exe"
if (-not (Test-Path $whisperExe) -or $Force) {
    $tmpDir = Join-Path $Download "whisper-extract"
    Remove-Item -Recurse -Force $tmpDir -ErrorAction SilentlyContinue
    Expand-Archive -Force $whisperZip $tmpDir
    $src = if (Test-Path (Join-Path $tmpDir "Release\whisper-server.exe")) {
        Join-Path $tmpDir "Release"
    } else {
        $tmpDir
    }
    New-Item -ItemType Directory -Force -Path (Join-Path $Root "whisper") | Out-Null
    Copy-Item -Recurse -Force (Join-Path $src "*") (Join-Path $Root "whisper")
    Remove-Item -Recurse -Force $tmpDir -ErrorAction SilentlyContinue
}
Write-Host "    whisper-server: $whisperExe"

# ---------------------------------------------------------------------------
#  Whisper model
# ---------------------------------------------------------------------------
Write-Step "Whisper model ggml-$Model.bin"
$modelPath = Join-Path $Root "models\ggml-$Model.bin"
Get-RemoteFile "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-$Model.bin" $modelPath

# ---------------------------------------------------------------------------
#  Piper TTS
# ---------------------------------------------------------------------------
Write-Step "Piper $PiperVersion (Python venv)"
$venv = Join-Path $Root ".venv"
$python = Join-Path $venv "Scripts\python.exe"
if (-not (Test-Path $python)) {
    if (Get-Command uv -ErrorAction SilentlyContinue) {
        & uv venv $venv --python 3.14
    }
    else {
        $py314 = Get-Command py -ErrorAction SilentlyContinue
        if (-not $py314) { throw "Python 3.14 is required (onnxruntime has no 3.15 wheels). Install it or uv." }
        & py -3.14 -m venv $venv
    }
    if ($LASTEXITCODE -ne 0) { throw "failed to create venv" }
}

& $python -c "import piper_tts" 2>$null
if ($LASTEXITCODE -ne 0 -or $Force) {
    $wheel = Join-Path $Download "piper_tts-$PiperVersion-cp39-abi3-win_amd64.whl"
    Get-RemoteFile "https://github.com/OHF-Voice/piper1-gpl/releases/download/v$PiperVersion/piper_tts-$PiperVersion-cp39-abi3-win_amd64.whl" $wheel
    if (Get-Command uv -ErrorAction SilentlyContinue) {
        & uv pip install --python $python $wheel
    }
    else {
        & $python -m pip install --upgrade pip
        & $python -m pip install $wheel
    }
    if ($LASTEXITCODE -ne 0) { throw "failed to install piper-tts" }
}
Write-Host "    python: $python"

# ---------------------------------------------------------------------------
#  Voice
# ---------------------------------------------------------------------------
Write-Step "Piper voice $Voice"
$voicePath = Join-Path $Root "voices\$Voice.onnx"
if ($Voice -notmatch '^(?<lang>[a-z]{2})_(?<region>[A-Z]{2})-(?<name>[a-z]+)-(?<quality>[a-z]+)$') {
    throw "Voice must look like ru_RU-irina-medium"
}
$voiceUrl = "https://huggingface.co/rhasspy/piper-voices/resolve/main/$($Matches.lang)/$($Matches.lang)_$($Matches.region)/$($Matches.name)/$($Matches.quality)/$Voice.onnx"
Get-RemoteFile $voiceUrl $voicePath
Get-RemoteFile "$voiceUrl.json" "$voicePath.json"

# ---------------------------------------------------------------------------
#  Firewall + summary
# ---------------------------------------------------------------------------
if ($OpenFirewall) {
    Write-Step "Windows Firewall (TCP $Port)"
    try {
        if (-not (Get-NetFirewallRule -DisplayName "blespeaker local AI (TCP $Port)" -ErrorAction SilentlyContinue)) {
            New-NetFirewallRule -DisplayName "blespeaker local AI (TCP $Port)" `
                -Direction Inbound -Action Allow -Protocol TCP -LocalPort $Port `
                -Profile Private | Out-Null
            Write-Host "    rule added"
        }
        else {
            Write-Host "    rule already exists"
        }
    }
    catch {
        Write-Warning "Could not add the firewall rule (run PowerShell as Administrator): $_"
    }
}

$ip = Get-LanAddress $LanIp
$ble = Join-Path (Split-Path -Parent $Root) "ble_speaker.py"

Write-Step "Ready"
Write-Host "    server : .\run.ps1 -Port $Port"
Write-Host "    health : http://${ip}:$Port/health"
$command = @'
python ble_speaker.py provision --key= --stt-url "http://{0}:{1}/v1" --stt-model "{2}" --chat-url "http://{0}:{1}/v1" --chat-model "qwen3.5:4b" --tts-url "http://{0}:{1}/v1" --tts-model "piper-local" --tts-voice "{3}"
'@ -f $ip, $Port, $Model, $Voice

Write-Host ""
Write-Host "Provision the speaker (from the tools directory):" -ForegroundColor Yellow
Write-Host ("    " + $command.Trim())
Write-Host "Add --ssid/--pass if the speaker is not on Wi-Fi yet." -ForegroundColor DarkGray
