# Where the game program, its data and the game files are on this PC. Used by setup.ps1 and the
# play_coop_*.ps1 scripts. In this order:
#   1. what -Data / -Disc say;
#   2. run\data and disc in this folder, with the program from ac4-port\tools\build.ps1 (developers);
#   3. what AC4-Launcher.exe set up (its launcher.ini): <install>\build\ac4.exe, and the saves in
#      Saved Games\ARMORED CORE 4 that the launcher's own Play button uses.

function Get-LauncherPaths([string]$Base) {
  $found = @{}
  $files = @((Join-Path $Base 'ac4-port\launcher.ini'), (Join-Path $Base 'launcher.ini'))
  if ($env:LOCALAPPDATA) { $files += Join-Path $env:LOCALAPPDATA 'AC4 Port\launcher.ini' }
  foreach ($f in $files) {
    if (-not (Test-Path -LiteralPath $f)) { continue }
    $section = ''
    foreach ($line in (Get-Content -LiteralPath $f -Encoding UTF8)) {
      if ($line -match '^\s*\[(.+?)\]') { $section = $Matches[1]; continue }
      if ($section -eq 'paths' -and $line -match '^\s*(\w+)\s*=\s*(.*?)\s*$' -and $Matches[2]) { $found[$Matches[1]] = $Matches[2].Trim('"') }
    }
    if ($found.Count) { break }
  }
  if (-not $found['install']) { $found['install'] = Join-Path $Base 'ac4-port\local' }
  if (-not $found['user']) {
    $saved = (Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders' -ErrorAction SilentlyContinue).'{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}'
    $saved = if ($saved) { [Environment]::ExpandEnvironmentVariables($saved) } else { Join-Path $env:USERPROFILE 'Saved Games' }
    $found['user'] = Join-Path $saved 'ARMORED CORE 4'
  }
  return $found
}

# Prepared game data: what the launcher's "Prepare files" step (or run\data) holds.
function Test-GameData([string]$Data) {
  return $Data -and (Test-Path -LiteralPath (Join-Path $Data 'game\BLUS30027\eboot.elf'))
}

function Resolve-CoopInstall([string]$Base, [string]$Data = '', [string]$Disc = '') {
  $full = { param($p) if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $Base $p } }
  $launcher = Get-LauncherPaths $Base
  $user = ''
  if ($Data) {
    $dir = & $full $Data
  } elseif (Test-GameData (Join-Path $Base 'run\data')) {
    $dir = Join-Path $Base 'run\data'
  } else {
    $dir = $launcher['install']
    $user = $launcher['user']
  }
  $programs = @((Join-Path $Base 'ac4-port\local\build\release\ac4.exe'), (Join-Path $dir 'build\ac4.exe'), (Join-Path $launcher['install'] 'build\ac4.exe'))
  if ($user) { $programs = $programs[1, 0] }  # the launcher's install: its own program first
  $exe = $programs | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
  if ($Disc) { $discDir = & $full $Disc }
  elseif (Test-Path -LiteralPath (Join-Path $Base 'disc\PS3_GAME')) { $discDir = Join-Path $Base 'disc' }
  else { $discDir = $launcher['disc'] }
  $flash = Join-Path $dir 'dev_flash'
  if (-not (Test-Path -LiteralPath $flash)) { $flash = Join-Path $dir 'game\dev_flash' }
  return [pscustomobject]@{
    Exe = $exe; Data = $dir; Disc = $discDir; Flash = $flash; User = $user
    Overlay = Join-Path $Base 'payload\overlay_coop'
  }
}

# Stops with what to do about it when something the game needs is missing.
function Assert-CoopInstall($Install) {
  $again = "Run setup.bat and follow what it says."
  if (-not (Test-GameData $Install.Data)) { throw "No prepared game data in '$($Install.Data)'. $again" }
  if (-not $Install.Exe) { throw "ac4.exe has not been built yet. $again" }
  if (-not $Install.Disc -or -not (Test-Path -LiteralPath (Join-Path $Install.Disc 'PS3_GAME'))) { throw "The game folder (the one with PS3_GAME in it) was not found: '$($Install.Disc)'. $again" }
  if (-not (Test-Path -LiteralPath (Join-Path $Install.Overlay 'coop_overlay.txt'))) { throw "The co-op mission files are missing or from an older version ('$($Install.Overlay)'). $again" }
}

# A data folder of its own for a second game on this PC (saves, settings and logs apart).
function New-SecondData([string]$From, [string]$To) {
  Write-Host "Making a second data folder for the game on this PC: $To (once, about 350 MB)..." -ForegroundColor Yellow
  robocopy $From $To /E /XD (Join-Path $From 'runs') (Join-Path $From 'build') (Join-Path $From 'tools') (Join-Path $From 'downloads') /NFL /NDL /NJH /NJS /NP | Out-Null
  if ($LASTEXITCODE -ge 8) { throw "Could not copy '$From' to '$To' (robocopy $LASTEXITCODE)." }
}

function Install-SteamApi([string]$Base, [string]$ExeDir) {
  if (Test-Path -LiteralPath (Join-Path $ExeDir 'steam_api64.dll')) { return }
  Write-Host "steam_api64.dll not found next to ac4.exe; getting it from Steamworks.NET..." -ForegroundColor Yellow
  & (Join-Path $Base 'tools\install_steam_api.ps1') -OutDir $ExeDir
}

# Starts the game. The password goes through the environment: other programs can read a command line.
function Start-CoopGame($Install, [string[]]$CoopArgs, [string]$Password, [string]$Fps, [bool]$Windowed) {
  $list = @('--data', $Install.Data, '--disc', $Install.Disc, '--flash', $Install.Flash, '--fps', $Fps,
            '--test-overlay', $Install.Overlay, '--keep-runs', '8')
  if ($Install.User) { $list += @('--user', $Install.User) }
  if ($Windowed) { $list += '--windowed' }
  $env:AC4_COOP_KEY = $Password
  try { & $Install.Exe @list @CoopArgs } finally { Remove-Item Env:AC4_COOP_KEY -ErrorAction SilentlyContinue }
}
