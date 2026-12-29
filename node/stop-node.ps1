<#
.SYNOPSIS
    Stop the DigiStamp node stack (DigiAsset for Windows, IPFS, DigiByte) and
    optionally disable auto-start or fully uninstall.

.MODES
    (default)          Stop everything running now (graceful where possible).
                       Boot tasks stay, so it all restarts on next boot.
    -DisableAutostart  Also remove the boot tasks so nothing restarts on boot.
    -Uninstall         Stop, remove boot tasks + firewall rules, and delete the
                       DigiAsset folder. DigiByte Core and its blockchain in
                       -DigiByteDir are LEFT in place (removing those is a
                       separate, destructive choice).

.USAGE
    powershell -ExecutionPolicy Bypass -File .\stop-node.ps1
    powershell -ExecutionPolicy Bypass -File .\stop-node.ps1 -DisableAutostart
    powershell -ExecutionPolicy Bypass -File .\stop-node.ps1 -Uninstall
#>
[CmdletBinding()]
param(
    [string]$DigiAssetDir = "C:\DigiAssetWindows",
    [string]$DigiByteDir  = "C:\DigiByte",
    [switch]$DisableAutostart,
    [switch]$Uninstall
)
$ErrorActionPreference = "Continue"
# IPFS (kubo) answers 403 Forbidden to a POST whose User-Agent starts with "Mozilla" (its
# guard against web pages calling the API), and Windows PowerShell's default User-Agent
# does - so every web call here identifies itself as this script instead.
$PSDefaultParameterValues['Invoke-RestMethod:UserAgent'] = 'DigiAssetWindows-scripts'
$PSDefaultParameterValues['Invoke-WebRequest:UserAgent'] = 'DigiAssetWindows-scripts'
$ScriptVersion = '1.6.0'

# Elevation (needed to stop SYSTEM tasks / remove firewall rules).
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        $a = "-ExecutionPolicy Bypass -File `"$PSCommandPath`" -DigiAssetDir `"$DigiAssetDir`" -DigiByteDir `"$DigiByteDir`""
        if ($DisableAutostart) { $a += " -DisableAutostart" }
        if ($Uninstall)        { $a += " -Uninstall" }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $a
        return
    }
    else { throw "Run this in an elevated (Administrator) PowerShell." }
}

function Read-Cfg([string]$path) {
    $h = @{}
    if (Test-Path $path) { foreach ($l in Get-Content $path) { $t=$l.Trim(); if ($t -and -not $t.StartsWith("#")) { $i=$t.IndexOf("="); if ($i -gt 0){ $h[$t.Substring(0,$i).Trim()]=$t.Substring($i+1).Trim() } } } }
    return $h
}

# Task + firewall names must match what setup-digiasset.ps1 creates (plus the
# legacy headless task names so an older install is cleaned up too).
$tasks = "DigiStampNode", "DigiStampWallet", "DigiStampMaintenance", "DigiStampIPFS", "DigiStampDigiByte"

Write-Host "=== Stopping DigiStamp node stack  (v$ScriptVersion) ===" -ForegroundColor Cyan

# 0. Stop the supervisor FIRST ------------------------------------------
# The logon task (DigiStampNode) runs setup-digiasset.ps1 -Mode LaunchNode, which
# restarts DigiByte-Qt, IPFS Desktop and the node whenever one is not running. Left
# running while we wait for the clean shutdowns below, it started them again, and
# they were then force-killed at the end. So: hold its pause file (it checks it
# before every restart), then end the task. Ending the task stops only the launcher
# script - the apps it started are separate processes and shut down cleanly below.
# The pause file is removed again at the end, so the next logon starts normally.
$pauseFile = Join-Path $DigiAssetDir 'supervisor.pause'
try { Set-Content -Path $pauseFile -Value "$(Get-Date -Format s) stop-node: stopping the node stack" -Encoding ASCII } catch {}
if (Get-ScheduledTask -TaskName 'DigiStampNode' -ErrorAction SilentlyContinue) {
    Stop-ScheduledTask -TaskName 'DigiStampNode' -ErrorAction SilentlyContinue
    Write-Host "  supervisor (DigiStampNode) stopped." -ForegroundColor Green
}
# A pool box's watchdog (pool-autostart.ps1, task DigiStampPool) starts DigiByte, IPFS
# and the node itself when the box has no DigiStampNode task, and its task re-runs every
# 5 minutes. This file tells it to leave the stack down until the next reboot.
$stoppedFile = Join-Path $DigiAssetDir 'stack.stopped'
$poolWatchdog = [bool](Get-ScheduledTask -TaskName 'DigiStampPool' -ErrorAction SilentlyContinue)
if ($poolWatchdog) {
    try { Set-Content -Path $stoppedFile -Value "$(Get-Date -Format s) stop-node: stopped by hand" -Encoding ASCII } catch {}
}

# 1. Graceful stops -----------------------------------------------------
# DigiByte: ask it to stop cleanly via RPC (a hard kill can corrupt chainstate
# and force a multi-hour reindex on next start).
$cfg = Read-Cfg (Join-Path $DigiAssetDir "config.cfg")
# The ports are in config.cfg when setup-digiasset.ps1 -Mode SetPorts changed them.
$ipfsPort = if ($cfg["ipfsswarmport"]) { $cfg["ipfsswarmport"] } else { "4001" }
$dgbPort  = if ($cfg["digibyteport"])  { $cfg["digibyteport"] }  else { "12024" }
$rules = "DigiStamp IPFS swarm (TCP $ipfsPort)", "DigiStamp IPFS swarm (UDP $ipfsPort)", "DigiByte P2P (TCP $dgbPort)"
if ($cfg["rpcuser"] -and $cfg["rpcpassword"]) {
    $port = 14022; if ($cfg["rpcport"]) { try { $port=[int]$cfg["rpcport"] } catch {} }
    try {
        $b64=[Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
        Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType "text/plain" -Headers @{Authorization="Basic $b64"} -TimeoutSec 6 -Body '{"jsonrpc":"1.0","id":"stop","method":"stop","params":[]}' | Out-Null
        Write-Host "  DigiByte Core: clean shutdown requested." -ForegroundColor Green
    } catch { Write-Host "  DigiByte Core: RPC stop failed (may already be down)." -ForegroundColor Yellow }
}
# DigiAsset node: clean shutdown via its CLI (avoids a torn chain.db).
$cli = Join-Path $DigiAssetDir 'DigiAssetWindows-cli.exe'
if ((Test-Path $cli) -and (Get-Process DigiAssetWindows,DigiAssetCore -EA SilentlyContinue)) {
    try { Push-Location $DigiAssetDir; & $cli shutdown 2>$null | Out-Null; Pop-Location } catch { try{Pop-Location}catch{} }
}
# IPFS: graceful shutdown via API (safe to force-stop afterwards if needed).
try { Invoke-RestMethod -Uri "http://127.0.0.1:5001/api/v0/shutdown" -Method Post -TimeoutSec 6 | Out-Null; Write-Host "  IPFS: shutdown requested." -ForegroundColor Green } catch {}

# Wait for DigiByte + the node to exit CLEANLY (up to 90s) before any force-kill,
# so we don't corrupt the DigiByte chainstate by killing it mid-flush.
Write-Host "  waiting for a clean shutdown (up to 90s)..." -ForegroundColor Gray
for ($i=0; $i -lt 180 -and (Get-Process digibyte-qt,digibyted,DigiAssetWindows,DigiAssetCore -EA SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
if (Get-Process digibyte-qt,digibyted -EA SilentlyContinue) {
    Write-Host "  WARNING: DigiByte did not stop within 90s - force-stopping now (it may recheck blocks on next start)." -ForegroundColor Yellow
}

# 2. Stop the scheduled tasks + any stragglers (incl. the legacy exe name) ----
foreach ($t in $tasks) {
    if (Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue) { Stop-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue }
}
foreach ($p in "DigiAssetWindows", "DigiAssetCore", "digibyte-qt", "digibyted", "IPFS Desktop", "ipfs") {
    Get-Process $p -ErrorAction SilentlyContinue | ForEach-Object { $_ | Stop-Process -Force -ErrorAction SilentlyContinue; Write-Host "  stopped $p" -ForegroundColor Green }
}
# Everything is down and the supervisor is not running, so the pause has done its
# job. Removed now, or the next logon's launcher would sit paused for up to 6 hours.
Remove-Item -LiteralPath $pauseFile -Force -ErrorAction SilentlyContinue

if (-not $DisableAutostart -and -not $Uninstall) {
    Write-Host "`nStopped. Auto-start tasks are still in place - the node can come back at your" -ForegroundColor Green
    Write-Host "next login, or within ~6 hours (a maintenance task re-checks it)." -ForegroundColor Green
    if ($poolWatchdog) {
        Write-Host "The pool watchdog leaves it down until the next reboot. To start it again now:" -ForegroundColor Green
        Write-Host "  Remove-Item `"$stoppedFile`"" -ForegroundColor White
    }
    Write-Host "To keep it from restarting:  -DisableAutostart" -ForegroundColor Gray
    Write-Host "To remove everything:        -Uninstall" -ForegroundColor Gray
    return
}

# 3. Remove boot tasks --------------------------------------------------
foreach ($t in $tasks) {
    if (Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue) { Unregister-ScheduledTask -TaskName $t -Confirm:$false; Write-Host "  removed boot task $t" -ForegroundColor Green }
}
# The pool watchdog would start the stack again after the next reboot.
if ($poolWatchdog) {
    Stop-ScheduledTask -TaskName 'DigiStampPool' -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName 'DigiStampPool' -Confirm:$false -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $stoppedFile -Force -ErrorAction SilentlyContinue
    Write-Host "  removed the pool watchdog task DigiStampPool (pool-autostart.ps1 puts it back)." -ForegroundColor Green
}

if (-not $Uninstall) {
    Write-Host "`nStopped and auto-start disabled. Files + config are left in place." -ForegroundColor Green
    return
}

# 4. Full uninstall -----------------------------------------------------
Write-Host "`n-Uninstall will DELETE $DigiAssetDir (DigiAsset node, IPFS, config, logs)" -ForegroundColor Yellow
Write-Host "and remove the firewall rules + boot tasks." -ForegroundColor Yellow
Write-Host "DigiByte Core and its blockchain in $DigiByteDir are LEFT in place." -ForegroundColor Yellow
$ans = Read-Host "Type DELETE to confirm"
if ($ans -ne "DELETE") { Write-Host "Cancelled - nothing removed." -ForegroundColor Yellow; return }

foreach ($r in $rules) {
    if (Get-NetFirewallRule -DisplayName $r -ErrorAction SilentlyContinue) { Remove-NetFirewallRule -DisplayName $r; Write-Host "  removed firewall rule: $r" -ForegroundColor Green }
}
[Environment]::SetEnvironmentVariable("IPFS_PATH", $null, "Machine")
if (Test-Path $DigiAssetDir) { Remove-Item -LiteralPath $DigiAssetDir -Recurse -Force; Write-Host "  removed $DigiAssetDir" -ForegroundColor Green }
Write-Host "`nUninstalled the DigiAsset node." -ForegroundColor Green
Write-Host "DigiByte Core (in $DigiByteDir) and IPFS Desktop are separate installed apps." -ForegroundColor Gray
Write-Host "Remove them from Settings > Apps if you want them gone too (blockchain data is in $DigiByteDir\data)." -ForegroundColor Gray
