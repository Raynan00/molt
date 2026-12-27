<#
.SYNOPSIS
  Fetches a portable Windows C++ toolchain for building the molt host. No admin rights, nothing
  installed system-wide: delete the folder to remove it.

.DESCRIPTION
  LLVM (clang-cl, lld-link), CMake, Ninja, and Microsoft's CRT + Windows SDK headers and import
  libraries via xwin (https://github.com/Jake-Shadle/xwin).

  The CRT and SDK are covered by Microsoft's licence: https://go.microsoft.com/fwlink/?LinkId=2086102
  Pass -AcceptMicrosoftLicense to confirm you accept it.

  You don't need this if you already have Visual Studio 2022+ with the C++ workload.
#>
param(
    [string]$Destination = (Join-Path $env:LOCALAPPDATA 'molt-toolchain'),
    [switch]$AcceptMicrosoftLicense
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not $AcceptMicrosoftLicense) {
    throw "Read https://go.microsoft.com/fwlink/?LinkId=2086102 and re-run with -AcceptMicrosoftLicense."
}

$cache = Join-Path $Destination 'downloads'
New-Item -ItemType Directory -Force $cache | Out-Null

# Downloads one release asset and checks it against the SHA-256 GitHub publishes for it.
function Get-Asset([string]$Repo, [string]$Tag, [string]$Pattern) {
    $release = Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/tags/$Tag" -Headers @{ 'User-Agent' = 'molt-setup' }
    $asset = $release.assets | Where-Object { $_.name -match $Pattern } | Select-Object -First 1
    if (-not $asset) { throw "$Repo $Tag has no asset matching $Pattern" }
    $file = Join-Path $cache $asset.name
    if (-not ((Test-Path $file) -and (Get-Item $file).Length -eq $asset.size)) {
        Write-Host "Downloading $($asset.name) ($([math]::Round($asset.size / 1MB)) MB)"
        & curl.exe -fsSL --retry 3 -o $file $asset.browser_download_url
        if ($LASTEXITCODE) { throw "download failed: $($asset.name)" }
    }
    if ($asset.digest) {
        $want = $asset.digest -replace '^sha256:', ''
        $got = (Get-FileHash $file -Algorithm SHA256).Hash
        if ($got -ne $want) { Remove-Item $file; throw "SHA-256 mismatch for $($asset.name)" }
    } else {
        Write-Warning "$($asset.name): no published digest, not verified"
    }
    $file
}

function Expand-To([string]$Archive, [string]$Name) {
    $dir = Join-Path $Destination $Name
    if (Test-Path (Join-Path $dir '.complete')) { return }
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    New-Item -ItemType Directory $dir | Out-Null
    Write-Host "Extracting $Name"
    & "$env:SystemRoot\System32\tar.exe" -xf $Archive -C $dir
    if ($LASTEXITCODE) { throw "extract failed: $Archive" }
    # Lift a single top-level folder, so paths don't carry version numbers.
    $top = @(Get-ChildItem $dir)
    if ($top.Count -eq 1 -and $top[0].PSIsContainer) {
        Get-ChildItem -Force $top[0].FullName | Move-Item -Destination $dir
        Remove-Item $top[0].FullName
    }
    New-Item -ItemType File (Join-Path $dir '.complete') | Out-Null
}

Expand-To (Get-Asset 'ninja-build/ninja' 'v1.13.1' '^ninja-win\.zip$') 'ninja'
Expand-To (Get-Asset 'Kitware/CMake' 'v4.2.1' 'windows-x86_64\.zip$') 'cmake'
Expand-To (Get-Asset 'Jake-Shadle/xwin' '0.10.0' 'x86_64-pc-windows-msvc\.tar\.gz$') 'xwin'
Expand-To (Get-Asset 'llvm/llvm-project' 'llvmorg-22.1.8' '^clang\+llvm-.*x86_64-pc-windows-msvc\.tar\.xz$') 'llvm'

$sdk = Join-Path $Destination 'winsdk'
if (-not (Test-Path (Join-Path $sdk '.complete'))) {
    Write-Host 'Fetching the Microsoft CRT and Windows SDK'
    if (Test-Path $sdk) { Remove-Item -Recurse -Force $sdk }
    & (Join-Path $Destination 'xwin\xwin.exe') --accept-license --arch x86_64 `
        --cache-dir (Join-Path $cache 'xwin') splat --output $sdk `
        --use-winsysroot-style --preserve-ms-arch-notation --disable-symlinks
    if ($LASTEXITCODE) { throw 'xwin failed' }
    New-Item -ItemType File (Join-Path $sdk '.complete') | Out-Null
}
Write-Host "Toolchain ready in $Destination"
Write-Host 'Build with: .\tools\build.ps1'
