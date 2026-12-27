<#
.SYNOPSIS
  Starts Desk with the MOLT_* settings from .env. Only Desk sees them, not the calling shell.
.EXAMPLE
  .\tools\desk.ps1
.EXAMPLE
  .\tools\desk.ps1 -Model anthropic/claude-sonnet-5.5 -Data C:\Temp\try-desk
#>
param(
    [string] $Model,  # overrides MOLT_MODEL
    [string] $Data,   # where notes and versions are kept, instead of the usual place
    [switch] $Demo
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$start = [System.Diagnostics.ProcessStartInfo]::new((Join-Path $root 'build\examples\desk\desk.exe'))
$start.UseShellExecute = $false
$file = Join-Path $root '.env'
if (Test-Path -LiteralPath $file) {
    foreach ($line in Get-Content -LiteralPath $file) {
        if ($line -match '^\s*(MOLT_\w+)\s*=\s*(.*?)\s*$') { $start.EnvironmentVariables[$Matches[1]] = $Matches[2].Trim('"', "'") }
    }
}
if ($Model) { $start.EnvironmentVariables['MOLT_MODEL'] = $Model }
$arguments = @()
if ($Demo) { $arguments += '--demo' }
if ($Data) { $arguments += "--data `"$($Data.TrimEnd('\'))`"" }
$start.Arguments = $arguments -join ' '
[void][System.Diagnostics.Process]::Start($start)
