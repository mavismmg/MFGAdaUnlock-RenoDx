# SPDX-License-Identifier: MIT
# 1.12.2 (item 4): puts the MFG Unlock standalone into a game that already has ReShade, for testing, and
# takes it out again. Every file replaced is copied first and checked; Restore puts the copies back.
#
#   Dormant: the standalone as winmm.dll beside ReShade. It must stay off (the log says "dormant").
#   Active:  ReShade's dxgi.dll is set aside and the standalone takes its place, alone.
#   Restore: ReShade's dxgi.dll back, the standalone removed.
param(
  [Parameter(Mandatory)] [ValidateSet('Dormant', 'Active', 'Restore')] [string] $Mode,
  [string] $GameDir = 'C:\Program Files (x86)\Steam\steamapps\common\Cyberpunk 2077\bin\x64',
  [string] $Standalone = '',
  [string] $ProcessName = 'Cyberpunk2077'
)
$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 has no $PSScriptRoot in parameter defaults.
if (-not $Standalone) { $Standalone = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\build\standalone\Release\mfgunlock-standalone.dll' }
$marker = [Text.Encoding]::ASCII.GetBytes('VK_LAYER_mfgunlock_core')

function Test-IsStandalone([string] $path) {
  if (-not (Test-Path -LiteralPath $path)) { return $false }
  $bytes = [IO.File]::ReadAllBytes($path)
  for ($i = 0; $i -le $bytes.Length - $marker.Length; $i++) {
    if ($bytes[$i] -ne $marker[0]) { continue }
    $match = $true
    for ($j = 1; $j -lt $marker.Length; $j++) { if ($bytes[$i + $j] -ne $marker[$j]) { $match = $false; break } }
    if ($match) { return $true }
  }
  return $false
}
function Copy-Checked([string] $from, [string] $to) {
  Copy-Item -LiteralPath $from -Destination $to -Force
  if ((Get-FileHash -LiteralPath $from).Hash -ne (Get-FileHash -LiteralPath $to).Hash) { throw "copy to $to does not match $from" }
}
function Remove-Standalone([string] $name) {
  $path = Join-Path $GameDir $name
  if (Test-Path -LiteralPath $path) {
    if (-not (Test-IsStandalone $path)) { throw "$path is not the MFG Unlock standalone; left alone" }
    Remove-Item -LiteralPath $path
    Write-Host "removed $name (standalone)"
  }
}

if (Get-Process -Name $ProcessName -ErrorAction SilentlyContinue) { throw "$ProcessName is running; close it first" }
if (-not (Test-Path -LiteralPath $GameDir)) { throw "no folder $GameDir" }
$dxgi = Join-Path $GameDir 'dxgi.dll'
$backup = Join-Path $GameDir 'dxgi.dll.before-standalone-test.bak'

switch ($Mode) {
  'Dormant' {
    if (-not (Test-Path -LiteralPath $Standalone)) { throw "no standalone at $Standalone" }
    $winmm = Join-Path $GameDir 'winmm.dll'
    if ((Test-Path -LiteralPath $winmm) -and -not (Test-IsStandalone $winmm)) { throw "$winmm exists and is not the standalone; left alone" }
    if (Test-IsStandalone $dxgi) { throw "dxgi.dll is the standalone (Active); run Restore first" }
    Copy-Checked $Standalone $winmm
    Write-Host "standalone installed as winmm.dll beside ReShade's dxgi.dll"
  }
  'Active' {
    if (-not (Test-Path -LiteralPath $Standalone)) { throw "no standalone at $Standalone" }
    Remove-Standalone 'winmm.dll'
    if (-not (Test-IsStandalone $dxgi)) {
      if (-not (Test-Path -LiteralPath $dxgi)) { throw "no dxgi.dll to set aside" }
      if (Test-Path -LiteralPath $backup) {
        if ((Get-FileHash -LiteralPath $dxgi).Hash -ne (Get-FileHash -LiteralPath $backup).Hash) { throw "$backup exists and differs from dxgi.dll; check it by hand" }
      } else {
        Copy-Checked $dxgi $backup
        Write-Host "ReShade's dxgi.dll copied to $(Split-Path -Leaf $backup)"
      }
    }
    Copy-Checked $Standalone $dxgi
    Write-Host "standalone installed as dxgi.dll (ReShade set aside)"
  }
  'Restore' {
    Remove-Standalone 'winmm.dll'
    if (Test-IsStandalone $dxgi) {
      if (-not (Test-Path -LiteralPath $backup)) { throw "dxgi.dll is the standalone and $backup is missing" }
      Copy-Checked $backup $dxgi
      Write-Host "ReShade's dxgi.dll restored (the copy $(Split-Path -Leaf $backup) is kept)"
    } elseif (-not (Test-Path -LiteralPath $dxgi) -and (Test-Path -LiteralPath $backup)) {
      # The panel's card moved the standalone away from dxgi.dll: the name is free, ReShade goes back.
      Copy-Checked $backup $dxgi
      Write-Host "ReShade's dxgi.dll restored (the copy $(Split-Path -Leaf $backup) is kept)"
    }
    if (-not (Test-Path -LiteralPath $dxgi)) { Write-Warning 'no dxgi.dll in the game folder' }
    Write-Host 'restored'
  }
}
