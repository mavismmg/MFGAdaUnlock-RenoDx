<#
.SYNOPSIS
  Prepares an MFG Unlock release and prints the publishing commands. It never
  pushes, tags or publishes anything.

.DESCRIPTION
  1.9.0. Checks, in order, and stops at the first problem:
    - the working tree is clean and the branch is not main;
    - the version string is the same in the six files that carry it;
    - docs/releases/<Version>.md exists and README.md mentions the version;
    - fork/main can fast-forward to HEAD (after a fetch; a commit made on
      GitHub means a rebase first);
    - the native addon builds (unless -SkipBuild).
  Then it writes build/release-<Version>/ with the two assets (the renamed
  .addon64 and, since 1.12.2, the standalone .dll; users need one) and body.md
  (the notes without their title, relative links made absolute), and prints
  the push, tag and gh commands for a person to run after the full gate.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\Prepare-Release.ps1 -Version 1.9.0 -Title "MFG Unlock 1.9.0 - ..."
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version,
  [Parameter(Mandatory = $true)][string]$Title,
  [string]$Remote = 'fork',
  [string]$Repository = 'mavismmg/MFGAdaUnlock-RenoDx',
  [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

function Stop-Release([string]$Message) {
  Write-Host "STOP: $Message" -ForegroundColor Red
  exit 1
}
function Step([string]$Message) { Write-Host "-- $Message" -ForegroundColor Cyan }

Step 'Working tree and branch'
$status = git status --porcelain
if ($status) { Stop-Release "the working tree has changes:`n$status" }
$branch = (git rev-parse --abbrev-ref HEAD).Trim()
if ($branch -eq 'main' -or $branch -eq 'HEAD') { Stop-Release "release from a feature branch, not '$branch'" }

Step "Version strings ($Version)"
$expected = @(
  @{ File = 'src/addons/mfgunlock/addon.cpp';                 Text = "MFG Unlock $Version - DLSS-G and XeMFG backends" },
  @{ File = 'src/addons/mfgunlock/addon_overlay.inl';         Text = "MFG Unlock $Version\nmethod=" },
  @{ File = 'src/addons/mfgunlock/panel_ui.hpp';              Text = "MFG Unlock | $Version by" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_controls.cpp'; Text = "MFG Unlock $Version\nstartup_failed=" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_notices.rc.in'; Text = "`"$Version.0\0`"" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_notices.rc.in'; Text = " FILEVERSION $($Version.Replace('.', ',')),0" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_notices.rc.in'; Text = " PRODUCTVERSION $($Version.Replace('.', ',')),0" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_notices.rc.in'; Text = "`"$Version\0`"" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_notices.rc.in'; Text = "MFG Unlock $Version - DLSS-G and XeMFG backends\0" },
  @{ File = 'src/addons/mfgunlock/xemfg/native_session.cpp';  Text = '\"addon\":\"' + $Version + '\"' }
)
$missing = @()
foreach ($item in $expected) {
  $content = [IO.File]::ReadAllText((Join-Path $root $item.File))
  if (-not $content.Contains($item.Text)) { $missing += "$($item.File): $($item.Text)" }
}
if ($missing.Count -gt 0) { Stop-Release ("version string not found:`n  " + ($missing -join "`n  ")) }

Step 'Release notes and README'
$notes = Join-Path $root "docs/releases/$Version.md"
if (-not (Test-Path $notes)) { Stop-Release "docs/releases/$Version.md does not exist" }
$readme = [IO.File]::ReadAllText((Join-Path $root 'README.md'))
if (-not $readme.Contains("docs/releases/$Version.md")) { Stop-Release "README.md does not link docs/releases/$Version.md" }

Step "Fast-forward of $Remote/main"
git fetch $Remote --quiet
if ($LASTEXITCODE -ne 0) { Stop-Release "git fetch $Remote failed" }
git merge-base --is-ancestor "$Remote/main" HEAD
if ($LASTEXITCODE -ne 0) {
  $ahead = git log --oneline "HEAD..$Remote/main"
  Stop-Release "$Remote/main has commits this branch does not (rebase onto it first):`n$ahead"
}
$tagExists = git tag --list $Version
if ($tagExists) { Stop-Release "tag $Version already exists" }

# The build folder with the native add-on: build/tests when configured with MFGUNLOCK_BUILD_XEMFG=ON,
# otherwise build/native (1.12.2: the add-on build used for the in-game tests).
$addonBuild = 'build/tests'
if (-not (Test-Path (Join-Path $root 'build/tests/xemfg/mfgunlock_native_xemfg.vcxproj')) -and
    (Test-Path (Join-Path $root 'build/native/xemfg/mfgunlock_native_xemfg.vcxproj'))) { $addonBuild = 'build/native' }
# 2.0.0: a tester build's label stays in the CMake cache; a release must not carry it.
$label = Select-String -Path (Join-Path $root "$addonBuild/CMakeCache.txt") -Pattern '^MFGUNLOCK_BUILD_LABEL:STRING=(.+)$' -ErrorAction SilentlyContinue
if ($label) { Stop-Release "$addonBuild is configured as test build '$($label.Matches[0].Groups[1].Value)'; run: cmake -DMFGUNLOCK_BUILD_LABEL= $addonBuild" }
$asset = Join-Path $root "$addonBuild/xemfg/Release/renodx-mfgunlock-native.addon64"
# 1.12.2: the standalone (ReShade's core with MFG Unlock inside), the second download; users take one of the two.
$standalone = Join-Path $root 'build/standalone/Release/mfgunlock-standalone.dll'
if (-not $SkipBuild) {
  Step 'Build'
  cmake --build $addonBuild --config Release --target mfgunlock_native_xemfg --parallel | Out-Null
  if ($LASTEXITCODE -ne 0) { Stop-Release 'the build failed' }
  cmake --build build/standalone --config Release --target mfgunlock_standalone --parallel | Out-Null
  if ($LASTEXITCODE -ne 0) { Stop-Release 'the standalone build failed' }
}
# 2.1.0: the download for 32-bit games, when the notes name it.
$with32 = ([IO.File]::ReadAllText($notes)).Contains('mfgunlock-32bit.zip')
if ($with32 -and -not $SkipBuild) {
  Step 'Build for 32-bit games'
  python tests/game32/build.py
  if ($LASTEXITCODE -ne 0) { Stop-Release 'the 32-bit build failed' }
}
if (-not (Test-Path $asset)) { Stop-Release "no build output at $asset" }
if (-not (Test-Path $standalone)) { Stop-Release "no standalone build output at $standalone" }
if (-not ([IO.File]::ReadAllText($notes)).Contains('only ONE')) { Stop-Release "docs/releases/$Version.md does not say to download only one of the two files" }

Step 'Release folder'
$out = Join-Path $root "build/release-$Version"
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item $asset (Join-Path $out 'renodx-mfgunlock.addon64') -Force
Copy-Item $standalone (Join-Path $out 'mfgunlock-standalone.dll') -Force
if ($with32) {
  python tools/package_game32.py $Version $out
  if ($LASTEXITCODE -ne 0) { Stop-Release 'the package for 32-bit games failed' }
}
$blob = "https://github.com/$Repository/blob/main"
$lines = [IO.File]::ReadAllLines($notes)
$start = 0
if ($lines.Length -gt 0 -and $lines[0].StartsWith('# ')) { $start = 1 }
while ($start -lt $lines.Length -and $lines[$start].Trim() -eq '') { $start++ }
$body = ($lines[$start..($lines.Length - 1)] -join "`n")
$body = $body.Replace('](../../', "]($blob/")
$body = $body.Replace('](../', "]($blob/docs/")
$body = [regex]::Replace($body, '\]\((\d+\.\d+\.\d+)\.md\)', "]($blob/docs/releases/`$1.md)")
[IO.File]::WriteAllText((Join-Path $out 'body.md'), $body, (New-Object Text.UTF8Encoding($false)))
$relative = $body | Select-String -Pattern '\]\((?!https?://|#)[^)]+\)' -AllMatches
if ($relative) { Write-Host "Note: body.md still has relative links: $($relative.Matches.Value -join ', ')" -ForegroundColor Yellow }
$hash = (Get-FileHash (Join-Path $out 'renodx-mfgunlock.addon64') -Algorithm SHA256).Hash
$standaloneHash = (Get-FileHash (Join-Path $out 'mfgunlock-standalone.dll') -Algorithm SHA256).Hash

Write-Host ''
Write-Host "Prepared $Version from $branch at $((git rev-parse --short HEAD).Trim())." -ForegroundColor Green
Write-Host "  asset: $out\renodx-mfgunlock.addon64 (SHA-256 $hash)"
Write-Host "  asset: $out\mfgunlock-standalone.dll (SHA-256 $standaloneHash)"
$zip = ''
if ($with32) {
  $zip = " `"$out\mfgunlock-32bit.zip`""
  Write-Host "  asset: $out\mfgunlock-32bit.zip (SHA-256 $((Get-FileHash (Join-Path $out 'mfgunlock-32bit.zip') -Algorithm SHA256).Hash))"
}
Write-Host "  notes: $out\body.md"
Write-Host ''
Write-Host 'Nothing was pushed. After the full gate passes, run:' -ForegroundColor Yellow
Write-Host "  git push $Remote $branch"
Write-Host "  git push $Remote HEAD:main"
Write-Host "  git push $Remote HEAD:develop"
Write-Host "  git tag -a $Version -m `"$Title`""
Write-Host "  git push $Remote $Version"
Write-Host "  gh release create $Version -R $Repository --verify-tag --title `"$Title`" --notes-file `"$out\body.md`" `"$out\renodx-mfgunlock.addon64`" `"$out\mfgunlock-standalone.dll`"$zip"
