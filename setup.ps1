# One-command setup for the AC4 co-op mod. Run from the extracted release folder:
#   powershell -ExecutionPolicy Bypass -File setup.ps1 [-Disc <folder containing PS3_GAME>]
# Everything game-derived is generated on YOUR PC from YOUR copy of Armored Core 4 (BLUS30027).
# Run it again at any time (after an update, or when it stopped half way): finished steps are quick.
param([string]$Disc = "")
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
Set-Location -LiteralPath $root
. (Join-Path $root 'tools\coop_paths.ps1')

# 1. Game files: link the user's disc folder as .\disc
if ($Disc) {
  if (-not (Test-Path -LiteralPath (Join-Path $Disc "PS3_GAME"))) { throw "'$Disc' does not contain PS3_GAME." }
  if (-not (Test-Path -LiteralPath "$root\disc")) { New-Item -ItemType Junction -Path "$root\disc" -Target (Resolve-Path -LiteralPath $Disc).ProviderPath | Out-Null }
}
if (-not (Test-Path -LiteralPath "$root\disc\PS3_GAME")) { throw "Game files not found. Re-run with -Disc <folder that contains PS3_GAME>." }

# 2. Python (needed by the mission patcher). The Microsoft Store's stand-in is on the PATH without being one.
$python = foreach ($c in @(@('python'), @('py', '-3'))) {
  if (-not (Get-Command $c[0] -ErrorAction SilentlyContinue)) { continue }
  $v = ''
  try { $v = & $c[0] @($c | Select-Object -Skip 1) -c "import sys; print(sys.version_info[0])" 2>$null } catch { }
  if ("$v".Trim() -eq '3') { , $c; break }
}
if (-not $python) { throw "Python 3 is required (https://www.python.org/downloads/, tick 'Add python.exe to PATH')." }

# 3. The co-op mission files, from your disc
Write-Host "== Patching mission scripts ==" -ForegroundColor Cyan
& $python[0] @($python | Select-Object -Skip 1) "$root\tools\coop_patch.py"
if ($LASTEXITCODE -ne 0) { throw "coop_patch failed" }

# 4. The launcher (downloads the pinned toolchain once, ~250 MB). It is what turns your game into the
#    program: the game's code is generated and compiled in its "Set up" step.
if (-not (Test-Path -LiteralPath "$root\ac4-port\AC4-Launcher.exe")) {
  Write-Host "== Building the launcher ==" -ForegroundColor Cyan
  & "$root\ac4-port\tools\build-launcher.ps1"
}

# 5. The game itself
$dev = Join-Path $root 'run\data'
if ((Test-GameData $dev) -and (Get-ChildItem -LiteralPath "$root\ac4-port\local\gen\ppu" -Filter *.cpp -ErrorAction SilentlyContinue | Select-Object -First 1)) {
  Write-Host "== Building ac4.exe ==" -ForegroundColor Cyan
  & "$root\ac4-port\tools\bootstrap.ps1" -BuildOnly
  # The game's code first: hooks.txt and patches.txt take effect only when it is generated again (an update
  # without this builds, and lacks their fixes). Only files that change are written.
  & "$root\ac4-port\tools\build.ps1" -Config Release -Target ac4-recomp
  if ($LASTEXITCODE -ne 0) { throw "ac4-recomp build failed" }
  $game = Join-Path $dev 'game\BLUS30027'
  $rules = Join-Path $root 'ac4-port\src\runtime\game'
  $emit = @('emit', "$game\eboot.elf", "$root\ac4-port\local\gen\ppu")
  foreach ($m in 'libadec', 'libat3dec', 'libatrac3plus', 'libatxdec', 'libdmux', 'libdmuxpamf', 'libpamf', 'libsail', 'libsre', 'libvpost') { $emit += @('--module', "$game\lle\$m.elf") }
  $emit += @('--hooks', "$rules\hooks.txt", '--patches', "$rules\patches.txt")
  & "$root\ac4-port\local\build\release\ac4-recomp.exe" @emit
  if ($LASTEXITCODE -ne 0) { throw "generating the game's code failed" }
  & "$root\ac4-port\tools\build.ps1" -Config Release -Target ac4
  if ($LASTEXITCODE -ne 0) { throw "ac4 build failed" }
} else {
  Write-Host @"

== Your part, once ==
The launcher opens now. In it:
  1. choose your game folder:  $root\disc
  2. 'Prepare files' (needs your RPCS3 and the PS3 system software file PS3UPDAT.PUP)
  3. 'Set up' (it generates and compiles the game; this takes a while)
  4. close the launcher; this script then checks that everything is there.
"@ -ForegroundColor Yellow
  Start-Process -FilePath "$root\ac4-port\AC4-Launcher.exe" -WorkingDirectory "$root\ac4-port" -Wait
}

$install = Resolve-CoopInstall $root
Assert-CoopInstall $install
Write-Host @"

Setup finished: $($install.Exe)
Play: play_coop_host.bat (host) / play_coop_join.bat (joiner), or the play_coop_steam_*.bat pair.
Both players need the same version of the mod. See COOP_README.md.
"@ -ForegroundColor Green
