# Launch Armored Core 4 in 2-Player Campaign Co-op (JOIN mode)
# Usage:
#   .\play_coop_join.ps1 -HostAddr <address or name>[:port] [-Port 7777] [-Password <pw>] [-Data <folder>] [-LocalTest] [-Windowed]
#   .\play_coop_join.ps1 -Steam [-LobbyId <id>] [-Data <folder>] [-Windowed]
param(
  [string]$HostAddr = "",
  [ValidateRange(1, 65535)][int]$Port = 7777,
  [switch]$Steam,
  [AllowEmptyString()][string]$Password,
  [string]$LobbyId = "",
  [string]$Data = "",
  [string]$Disc = "",
  [string]$Fps = "60",
  [switch]$LocalTest,
  [switch]$Windowed
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'tools\coop_paths.ps1')

if (-not $Steam -and -not $HostAddr) {
  if (-not $LocalTest) { $HostAddr = Read-Host "Host's IP address or name (Enter for this PC)" }
  if (-not $HostAddr) { $HostAddr = "127.0.0.1" }
}
$HostAddr = $HostAddr.Trim()
if (-not $Steam -and -not $LocalTest -and -not $PSBoundParameters.ContainsKey('Password')) {
  $Password = Read-Host "Session password set on the Host (Enter for none)"
}

$install = Resolve-CoopInstall $PSScriptRoot $Data $Disc
Assert-CoopInstall $install
# Two games on one PC must not share a data folder (saves, settings, logs).
if (-not $Data -and -not $Steam -and ($LocalTest -or $HostAddr -match '^(127\.\d+\.\d+\.\d+|localhost)(:\d+)?$')) {
  $second = $install.Data.TrimEnd('\') + '2'
  if (-not (Test-GameData $second)) { New-SecondData $install.Data $second }
  $install.Data = $second
  $install.User = ''
}

if ($Steam) {
  Install-SteamApi $PSScriptRoot (Split-Path -Parent $install.Exe)
  Write-Host "=== Armored Core 4 - 2-Player Co-op [JOIN | Steam Spacewar] ===" -ForegroundColor Green
  if ($LobbyId) {
    Write-Host "Transport   : Steamworks P2P (joining lobby $LobbyId)"
    $coop = @('--coop-steam-join', $LobbyId.Trim())
  } else {
    Write-Host "Transport   : Steamworks P2P (auto-joining friend in Spacewar or waiting for Steam invite)"
    $coop = @('--coop-steam-join', 'auto')
  }
  $Password = ''
} else {
  $endpoint = if ($HostAddr -match ':\d+$') { $HostAddr } else { "${HostAddr}:${Port}" }
  Write-Host "=== Armored Core 4 - 2-Player Co-op [JOIN] ===" -ForegroundColor Green
  Write-Host "Connecting to Host at $endpoint"
  $coop = @('--coop-join', $endpoint)
}
Write-Host "Data folder : $($install.Data)"
Write-Host "Mission pack: $($install.Overlay)"
Start-CoopGame $install $coop $Password $Fps $Windowed.IsPresent
