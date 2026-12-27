<#
.SYNOPSIS
  Runs the model from .env on a file of example notes and prints every card it makes.
.EXAMPLE
  .\tools\eval.ps1 eval\unseen.txt -Runs 3
#>
param(
    [Parameter(Mandatory)] [string] $Cases,
    [int] $Runs = 1,
    [string] $Model,  # overrides MOLT_MODEL
    [switch] $Typing  # type the notes at a person's pace and time how soon each card appears
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$file = Join-Path $root '.env'
$saved = @{}
function Set-Setting($name, $value) { if (-not $saved.ContainsKey($name)) { $saved[$name] = [Environment]::GetEnvironmentVariable($name) }; [Environment]::SetEnvironmentVariable($name, $value) }
try {
    if (Test-Path -LiteralPath $file) {
        foreach ($line in Get-Content -LiteralPath $file) {
            if ($line -match '^\s*(MOLT_\w+)\s*=\s*(.*?)\s*$') { Set-Setting $Matches[1] $Matches[2].Trim('"', "'") }
        }
    }
    if ($Model) { Set-Setting 'MOLT_MODEL' $Model }
    & (Join-Path $root 'build\molt_eval.exe') @($(if ($Typing) { '--typing' }); $Cases; $Runs)
} finally {
    foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
}
