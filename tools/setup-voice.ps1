<#
.SYNOPSIS
  Fetches the speech recogniser for Desk's dictation (Ctrl+Space) into %LOCALAPPDATA%\molt-voice.
  Delete the folder to remove it.

.DESCRIPTION
  sherpa-onnx (https://github.com/k2-fsa/sherpa-onnx, Apache 2.0) running NVIDIA's Nemotron Speech Streaming model for
  English (https://huggingface.co/nvidia/nemotron-speech-streaming-en-0.6b).

  The model isn't part of this project and has its own licence. By downloading it you agree to NVIDIA's Open Model License:
  https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/

  It runs on the processor. The sound never leaves this computer. The words become part of your notes, and like the rest
  of them are sent to the model you set up for Desk.
#>
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$destination = Join-Path $env:LOCALAPPDATA 'molt-voice'
New-Item -ItemType Directory -Force $destination | Out-Null

# Downloads one release asset, checks it against the SHA-256 GitHub publishes for it, and unpacks it.
function Install-Part([string]$Name, [string]$Tag, [string]$Asset, [string[]]$Needs) {
    $dir = Join-Path $destination $Name
    if (Test-Path (Join-Path $dir '.complete')) { return }
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    New-Item -ItemType Directory $dir | Out-Null
    $release = Invoke-RestMethod "https://api.github.com/repos/k2-fsa/sherpa-onnx/releases/tags/$Tag" -Headers @{ 'User-Agent' = 'molt-setup' }
    $found = $release.assets | Where-Object { $_.name -eq $Asset }
    if (-not $found) { throw "sherpa-onnx $Tag has no $Asset" }
    $file = Join-Path $destination $Asset
    Write-Host "Downloading $Asset ($([math]::Round($found.size / 1MB)) MB)"
    & curl.exe -fsSL --retry 3 -o $file $found.browser_download_url
    if ($LASTEXITCODE) { throw "download failed: $Asset" }
    if (-not $found.digest) { Write-Warning "${Asset}: no published digest, not verified" }
    elseif ((Get-FileHash $file -Algorithm SHA256).Hash -ne ($found.digest -replace '^sha256:', '')) {
        Remove-Item $file
        throw "SHA-256 mismatch for $Asset"
    }
    & "$env:SystemRoot\System32\tar.exe" -xf $file -C $dir --strip-components 1
    if ($LASTEXITCODE) { throw "extract failed: $Asset" }
    Remove-Item $file
    foreach ($part in $Needs) { if (-not (Test-Path (Join-Path $dir $part))) { throw "$Asset has no $part" } }
    New-Item -ItemType File (Join-Path $dir '.complete') | Out-Null
}

Write-Host "The speech model is NVIDIA's, under its Open Model License:"
Write-Host '  https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/'
Install-Part 'engine' 'v1.13.8' 'sherpa-onnx-v1.13.8-win-x64-shared-MT-Release-no-tts-lib.tar.bz2' `
    @('lib\sherpa-onnx-c-api.dll', 'lib\onnxruntime.dll')
Install-Part 'model' 'asr-models' 'sherpa-onnx-nemotron-speech-streaming-en-0.6b-160ms-int8-2026-04-25.tar.bz2' `
    @('encoder.int8.onnx', 'decoder.int8.onnx', 'joiner.int8.onnx', 'tokens.txt')
Write-Host 'Ready. Press Ctrl+Space in Desk and talk.'
