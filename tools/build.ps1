<#
.SYNOPSIS
  Configures and builds molt with the portable toolchain from setup-toolchain.ps1.
.EXAMPLE
  .\tools\build.ps1 -Test
#>
param(
    [string] $Toolchain = (Join-Path $env:LOCALAPPDATA 'molt-toolchain'),
    [ValidateSet('Release', 'RelWithDebInfo')] [string] $Config = 'Release',
    [switch] $Test
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$build = Join-Path $root 'build'
$bin = (Join-Path $Toolchain 'llvm\bin').Replace('\', '/')
$sdk = (Join-Path $Toolchain 'winsdk').Replace('\', '/')
$cmake = Join-Path $Toolchain 'cmake\bin\cmake.exe'
if (-not (Test-Path $cmake)) { throw "No toolchain in $Toolchain. Run .\tools\setup-toolchain.ps1 first, or open the folder in Visual Studio." }

$include = Get-ChildItem (Join-Path $Toolchain 'winsdk\Windows Kits\10\Include') -Directory | Select-Object -Last 1
$rc = ("/I `"$($include.FullName)\um`" /I `"$($include.FullName)\shared`"").Replace('\', '/')
& $cmake -S $root -B $build -G Ninja "-DCMAKE_BUILD_TYPE=$Config" -DCMAKE_TRY_COMPILE_CONFIGURATION=Release `
    "-DCMAKE_MAKE_PROGRAM=$(Join-Path $Toolchain 'ninja\ninja.exe')" `
    "-DCMAKE_CXX_COMPILER=$bin/clang-cl.exe" "-DCMAKE_LINKER=$bin/lld-link.exe" `
    "-DCMAKE_AR=$bin/llvm-lib.exe" "-DCMAKE_RC_COMPILER=$bin/llvm-rc.exe" "-DCMAKE_MT=$bin/llvm-mt.exe" `
    "-DCMAKE_CXX_FLAGS=/winsysroot `"$sdk`"" "-DCMAKE_EXE_LINKER_FLAGS=/winsysroot:`"$sdk`"" "-DCMAKE_RC_FLAGS=$rc"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $cmake --build $build
if ($LASTEXITCODE) { exit $LASTEXITCODE }
if ($Test) { & (Join-Path $build 'molt_tests.exe'); exit $LASTEXITCODE }
