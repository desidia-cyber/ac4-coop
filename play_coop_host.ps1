# Launch Armored Core 4 in 2-Player Campaign Co-op (HOST mode)
# Usage:
#   .\play_coop_host.ps1 [-Port 7777] [-Password <pw>] [-Data <folder>] [-Disc <folder>] [-Fps 60] [-Windowed]
#   .\play_coop_host.ps1 -Steam [-Data <folder>] [-Disc <folder>] [-Fps 60] [-Windowed]
param(
  [ValidateRange(1, 65535)][int]$Port = 7777,
  [switch]$Steam,
  [AllowEmptyString()][string]$Password,
  [string]$Data = "",
  [string]$Disc = "",
  [string]$Fps = "60",
  [switch]$Windowed
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'tools\coop_paths.ps1')
$install = Resolve-CoopInstall $PSScriptRoot $Data $Disc
Assert-CoopInstall $install

if ($Steam) {
  Install-SteamApi $PSScriptRoot (Split-Path -Parent $install.Exe)
  Write-Host "=== Armored Core 4 - 2-Player Co-op [HOST | Steam Spacewar] ===" -ForegroundColor Cyan
  Write-Host "Transport   : Steamworks P2P (AppID 480 Spacewar - no IPs or port forwarding needed)"
  Write-Host "Lobby       : Friends-only lobby ID will be copied to clipboard & shown in window title"
  $coop = @('--coop-steam-host')
  $Password = ''
} else {
  Write-Host "=== Armored Core 4 - 2-Player Co-op [HOST] ===" -ForegroundColor Cyan
  Write-Host "Listening on UDP port $Port (allow UDP/$Port through Windows Firewall if playing over LAN/Internet)."
  if (-not $PSBoundParameters.ContainsKey('Password')) {
    $Password = Read-Host "Session password, the same on both PCs (Enter for none)"
  }
  if (-not $Password) { Write-Host "No password: anyone who can reach this port can take the partner's place." -ForegroundColor Yellow }
  $coop = @('--coop-host', "$Port")
}
Write-Host "Data folder : $($install.Data)"
Write-Host "Mission pack: $($install.Overlay)"
Start-CoopGame $install $coop $Password $Fps $Windowed.IsPresent
