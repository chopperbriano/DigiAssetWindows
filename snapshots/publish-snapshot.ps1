<#
.SYNOPSIS
    One command to refresh the fast-sync snapshot: build the DigiByte blockchain +
    DigiAsset chain.db archives, upload them to Cloudflare R2, rebuild + upload
    snapshot.json, verify it's live, and prune old local copies. Can register
    itself as a WEEKLY or DAILY scheduled task.

.DESCRIPTION
    Run on the always-on box that has BOTH a fully-synced DigiByte wallet and a
    fully-synced DigiAsset node. It stops them briefly for a clean snapshot, then
    restarts them (make-snapshot handles that). Requires rclone installed with a
    configured remote (default name 'r2') pointing at your R2 account.

    Paths (the standard layout): DigiByte in C:\DigiByte (data in C:\DigiByte\Data),
    node in C:\DigiAssetWindows.

.EXAMPLE
    # run once now
    powershell -ExecutionPolicy Bypass -File .\publish-snapshot.ps1

    # register a weekly job (Sundays 03:00) - runs while you're logged on (Autologon)
    powershell -ExecutionPolicy Bypass -File .\publish-snapshot.ps1 -Schedule

    # register a DAILY job (every day at 03:00)
    powershell -ExecutionPolicy Bypass -File .\publish-snapshot.ps1 -Schedule -Cadence Daily

    # also delete superseded archives from R2 so the bucket doesn't grow forever
    powershell -ExecutionPolicy Bypass -File .\publish-snapshot.ps1 -PruneRemote

    # already built the archives (e.g. ran make-snapshot.ps1 directly, or an upload
    # failed)? publish what's on disk instead of recompressing ~34 GB again:
    powershell -ExecutionPolicy Bypass -File .\publish-snapshot.ps1 -SkipBuild
#>
[CmdletBinding()]
param(
    [string]$BaseUrl      = 'https://pub-bd3f441e6b464d499ba583016accfa01.r2.dev',
    [string]$RcloneRemote = 'r2',
    [string]$Bucket       = 'digibyte-snapshots',
    [ValidateSet('both','digibyte','chaindb')][string]$Component = 'both',
    [string]$DigiByteDir  = 'C:\DigiByte',
    [string]$DigiAssetDir = 'C:\DigiAssetWindows',
    [string]$DataDir      = '',
    [int]   $Height       = 0,        # stamp both archives with this height (for a data-copy box with nothing running)
    [string]$OutDir       = 'C:\DigiAssetSnapshots',
    [int]   $KeepLocal    = 1,        # keep newest N local .tar.gz of each kind
    [int]   $StartWaitSec = 600,      # max wait for DigiByte / the node to answer RPC after a restart (polls; moves on when ready)
    [int]   $StopWaitSec  = 600,      # max wait for the node to exit cleanly after accepting shutdown
    [switch]$PruneRemote,             # delete superseded archives from R2 too
    [switch]$NoManifest,              # upload the archive(s) only; do NOT rebuild/replace snapshot.json
    # Skip step 1 and publish the archives ALREADY sitting in -OutDir. For when a
    # build succeeded but the publish didn't (make-snapshot.ps1 run directly, an
    # upload that failed, a cancelled run) - recompressing ~34 GB to republish the
    # exact same bytes is 20-60 wasted minutes. Every archive is size-checked
    # against its part file before anything is uploaded.
    [switch]$SkipBuild,
    [switch]$Schedule,                # register a scheduled task instead of running now
    [ValidateSet('Weekly','Daily')][string]$Cadence = 'Weekly',
    [string]$ScheduleDay  = 'Sunday', # weekly cadence only: which day to run
    [string]$ScheduleTime = '03:00',
    [switch]$Hidden,                  # scheduled task runs with NO window (default: a minimized window you can watch)
    [string]$LogDir       = ''        # where per-run logs go (default: <OutDir>\logs)
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$SCRIPT_VERSION = '1.5.1'
function Say($m,$c='Gray'){ Write-Host $m -ForegroundColor $c }
function Step($n,$m){ Write-Host ''; Write-Host "[$n] $m" -ForegroundColor Cyan }
$here     = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }

# Load defaults saved by setup-cloudflare-snapshots.ps1 (remote/bucket/publicUrl)
# so this script runs with NO arguments after a one-time setup. Anything passed on
# the command line still wins.
$cfgFile = Join-Path $here 'snapshot-config.json'
if (Test-Path $cfgFile) {
    try {
        $sc = Get-Content $cfgFile -Raw | ConvertFrom-Json
        if (-not $PSBoundParameters.ContainsKey('RcloneRemote') -and $sc.remote)    { $RcloneRemote = $sc.remote }
        if (-not $PSBoundParameters.ContainsKey('Bucket')       -and $sc.bucket)    { $Bucket       = $sc.bucket }
        if (-not $PSBoundParameters.ContainsKey('BaseUrl')      -and $sc.publicUrl) { $BaseUrl      = $sc.publicUrl }
    } catch { Say "  (couldn't read $cfgFile - using defaults)" 'Yellow' }
}
$makeSnap = Join-Path $here 'make-snapshot.ps1'
$remote   = "${RcloneRemote}:${Bucket}"
if (-not $LogDir) { $LogDir = Join-Path $OutDir 'logs' }

# --- Elevate (make-snapshot stops/starts services; scheduling needs admin) ---
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        Say 'Snapshot publish needs Administrator - approve the UAC prompt...' 'Yellow'
        $fwd = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -BaseUrl `"$BaseUrl`" -RcloneRemote `"$RcloneRemote`" -Bucket `"$Bucket`" -Component $Component -DigiByteDir `"$DigiByteDir`" -DigiAssetDir `"$DigiAssetDir`" -DataDir `"$DataDir`" -Height $Height -OutDir `"$OutDir`" -LogDir `"$LogDir`" -KeepLocal $KeepLocal -StartWaitSec $StartWaitSec -StopWaitSec $StopWaitSec"
        if ($PruneRemote) { $fwd += ' -PruneRemote' }
        if ($NoManifest)  { $fwd += ' -NoManifest' }
        if ($SkipBuild)   { $fwd += ' -SkipBuild' }
        if ($Hidden)      { $fwd += ' -Hidden' }
        if ($Schedule)    { $fwd += " -Schedule -Cadence $Cadence -ScheduleDay $ScheduleDay -ScheduleTime $ScheduleTime" }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $fwd; return
    } else { throw 'Run this in an elevated (Administrator) PowerShell.' }
}

# --- Schedule mode: register the weekly task and exit ------------------------
# -SkipBuild is a one-off recovery switch, never a scheduled mode: a recurring
# task that never rebuilds would re-upload the same frozen archives forever while
# looking like it was publishing fresh ones.
if ($Schedule -and $SkipBuild) {
    throw "-SkipBuild cannot be combined with -Schedule: the scheduled job must build a fresh snapshot each run, or it would republish the same stale archives forever. Register the task without -SkipBuild."
}
if ($Schedule) {
    # Visible by default (Minimized) so a console shows in the taskbar and you can
    # open it to watch a run live; -Hidden restores the old invisible behavior.
    # Either way every run is logged to $LogDir, so activity is reviewable.
    $winStyle = if ($Hidden) { 'Hidden' } else { 'Minimized' }
    $selfArg = "-NoProfile -WindowStyle $winStyle -ExecutionPolicy Bypass -File `"$PSCommandPath`" -BaseUrl `"$BaseUrl`" -RcloneRemote `"$RcloneRemote`" -Bucket `"$Bucket`" -Component $Component -DigiByteDir `"$DigiByteDir`" -DigiAssetDir `"$DigiAssetDir`" -OutDir `"$OutDir`" -LogDir `"$LogDir`" -KeepLocal $KeepLocal -StartWaitSec $StartWaitSec -StopWaitSec $StopWaitSec"
    if ($PruneRemote) { $selfArg += ' -PruneRemote' }
    $a = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $selfArg
    # Daily or weekly trigger. Each run snapshots the SAME height-consistent pair
    # (both DBs together), so cadence is purely how fresh new nodes' starting point
    # is - NOT a way to snapshot chain.db more often than the DigiByte chain (that
    # would put chain.db ahead of the wallet, which the manifest step rejects).
    $t = if ($Cadence -eq 'Daily') {
        New-ScheduledTaskTrigger -Daily -At $ScheduleTime
    } else {
        New-ScheduledTaskTrigger -Weekly -DaysOfWeek $ScheduleDay -At $ScheduleTime
    }
    $u = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable -ExecutionTimeLimit (New-TimeSpan -Hours 6)
    Register-ScheduledTask -TaskName 'DigiAssetSnapshotPublish' -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null
    $when = if ($Cadence -eq 'Daily') { "every day at $ScheduleTime" } else { "$ScheduleDay at $ScheduleTime" }
    Say "Snapshot task 'DigiAssetSnapshotPublish' registered ($Cadence): $when." 'Green'
    Say "Runs as $u -- ONLY WHILE THAT USER IS LOGGED ON. On an always-on box use" 'Yellow'
    Say "Autologon so a session exists at trigger time, or the task won't fire." 'Yellow'
    $winNote = if ($Hidden) { 'no window (review the log file)' } else { 'a MINIMIZED window - open it from the taskbar to watch a run live' }
    Say "Component: $Component.  Window: $winNote." 'White'
    Say "Every run is logged to:  $LogDir\publish-<timestamp>.log" 'White'
    Say "Each run briefly stops DigiByte + the node, snapshots both, restarts them, uploads to $remote, and refreshes snapshot.json." 'White'
    Say "Run it once now to confirm it works:  Start-ScheduledTask -TaskName DigiAssetSnapshotPublish" 'Gray'
    return
}

# --- Per-run logging ---------------------------------------------------------
# Capture the whole run to a timestamped file so activity is reviewable - vital
# for the unattended scheduled runs and for diagnosing a task that "didn't run
# right." Keeps the newest 14 logs. Non-fatal if it can't start.
$runLog = $null
try {
    if (-not (Test-Path $LogDir)) { New-Item -ItemType Directory -Force -Path $LogDir | Out-Null }
    $runLog = Join-Path $LogDir ("publish-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date))
    Start-Transcript -Path $runLog | Out-Null
    Get-ChildItem (Join-Path $LogDir 'publish-*.log') -EA SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -Skip 14 |
        Remove-Item -Force -EA SilentlyContinue
    Say "Logging this run to: $runLog" 'Gray'
} catch { Say "  (couldn't start run log: $($_.Exception.Message))" 'Yellow'; $runLog = $null }

# --- Preconditions -----------------------------------------------------------
if (-not (Get-Command rclone -ErrorAction SilentlyContinue)) { throw "rclone not found. Run setup-cloudflare-snapshots.ps1 once to install + configure it: .\setup-cloudflare-snapshots.ps1" }
# Verify the remote itself exists, not just the binary - otherwise the failure
# only surfaces AFTER archives are built (services stopped/restarted, GBs written).
$remotes = @(& rclone listremotes 2>$null)
if ($remotes -notcontains "${RcloneRemote}:") { throw "rclone remote '${RcloneRemote}:' is not configured. Run the one-time setup first: .\setup-cloudflare-snapshots.ps1 (it installs rclone + configures your R2 remote from your Cloudflare keys)." }
if (-not (Test-Path $makeSnap)) { throw "make-snapshot.ps1 not found next to this script ($makeSnap)." }
$flags = @('--s3-no-check-bucket','--s3-chunk-size','128M','--s3-upload-concurrency','8','--s3-disable-checksum','--progress')

Say '==============================================================' 'Cyan'
Say " Publish fast-sync snapshot ($Component) -> $remote   (v$SCRIPT_VERSION)" 'Cyan'
Say '==============================================================' 'Cyan'

# --- 1. Build the archives + part files (NO manifest here) -------------------
# Step 1 builds ARCHIVES ONLY in NON-INTERACTIVE mode. This is the fix for the
# weekly-task hang: the old code built the manifest here too, which prompts for
# the R2 URL via Read-Host and blocked the hidden scheduled run until timeout.
# The manifest is built once, correctly, in Step 3 (which passes -BaseUrl).
$step1Component = if ($Component -eq 'both') { 'archives' } else { $Component }
if ($SkipBuild) {
    Step 1 'Reusing the archives already in the output folder (-SkipBuild)'
    # Validate before uploading anything. The part file is authoritative for BOTH
    # the archive's name and its expected byte count, so a build that was killed
    # part-way (or an archive someone half-copied in) is caught HERE rather than
    # being published and breaking fast-sync for every new node.
    $wantParts = switch ($Component) {
        'digibyte' { @('digibyte-part.json') }
        'chaindb'  { @('chaindb-part.json') }
        default    { @('digibyte-part.json','chaindb-part.json') }
    }
    foreach ($pn in $wantParts) {
        $pf = Join-Path $OutDir $pn
        if (-not (Test-Path $pf)) {
            throw "-SkipBuild: $pn not found in $OutDir. There is nothing built to publish - run without -SkipBuild to build it first."
        }
        $part = $null
        try { $part = Get-Content $pf -Raw | ConvertFrom-Json } catch {}
        if (-not $part -or -not $part.file) { throw "-SkipBuild: $pn is unreadable or has no 'file' field. Rebuild without -SkipBuild." }
        $af = Join-Path $OutDir $part.file
        if (-not (Test-Path $af)) {
            throw "-SkipBuild: $pn refers to $($part.file), which is not in $OutDir. Rebuild without -SkipBuild."
        }
        $actual = (Get-Item $af).Length
        $expect = [int64]$part.sizeBytes
        if ($expect -gt 0 -and $actual -ne $expect) {
            throw "-SkipBuild: $($part.file) is $('{0:N0}' -f $actual) bytes but $pn records $('{0:N0}' -f $expect) - the local archive is incomplete (interrupted build?). Rebuild without -SkipBuild."
        }
        $age = ((Get-Date) - (Get-Item $af).LastWriteTime)
        Say ("  OK  {0}  ({1:N1} GB, height {2:N0}{3}, built {4:N1}h ago)" -f `
                $part.file, ($actual/1GB), [int]$part.height, `
                $(if ($part.version) { ", DigiByte $($part.version)" } else { '' }), $age.TotalHours) 'Green'
    }
    Say '  archives verified against their part files - nothing rebuilt.' 'Green'
} else {
Step 1 'Building snapshot archives (stops + restarts DigiByte / the node)'
# Build the argument list and only add -DataDir when it's set. Passing an EMPTY
# -DataDir through `powershell.exe -File` drops the empty token, so make-snapshot
# saw "-DataDir" with no value and failed ("Missing an argument for parameter").
$snapArgs = @('-NoProfile','-ExecutionPolicy','Bypass','-File',$makeSnap,
              '-Component',$step1Component,'-NonInteractive','-FromPublish',
              '-DigiByteDir',$DigiByteDir,'-DigiAssetDir',$DigiAssetDir,'-OutDir',$OutDir,
              '-StartWaitSec',"$StartWaitSec",'-StopWaitSec',"$StopWaitSec")
if ($DataDir) { $snapArgs += @('-DataDir',$DataDir) }
if ($Height -gt 0) { $snapArgs += @('-Height', "$Height") }
& powershell.exe @snapArgs
if ($LASTEXITCODE -ne 0) { throw "make-snapshot failed (exit $LASTEXITCODE)." }
}

# --- 2. Upload archives + part files -----------------------------------------
Step 2 "Uploading archives to $remote"
& rclone copy $OutDir "$remote/" --include "*.tar.gz" --include "*-part.json" @flags
if ($LASTEXITCODE -ne 0) { throw "rclone upload of archives failed (exit $LASTEXITCODE)." }

# --- 2b. Verify the uploaded archive bytes match locally ---------------------
# --s3-disable-checksum means rclone doesn't hash-verify multipart uploads, so a
# truncated/partial upload could otherwise be published and break fast-sync for
# EVERY new node. Compare each uploaded archive's size on R2 to the local part
# file's recorded size; abort before publishing the manifest on any mismatch.
Step '2b' 'Verifying uploaded archive integrity on R2'
foreach ($partName in 'digibyte-part.json','chaindb-part.json') {
    $pf = Join-Path $OutDir $partName
    if (-not (Test-Path $pf)) { continue }   # that component wasn't built this run
    $part = Get-Content $pf -Raw | ConvertFrom-Json
    $file = $part.file; $expect = [int64]$part.sizeBytes
    $info = @(& rclone lsjson "$remote/" --include $file --no-modtime 2>$null | ConvertFrom-Json)
    $got  = if ($info.Count -ge 1) { [int64]$info[0].Size } else { -1 }
    if ($got -ne $expect) {
        throw "Upload integrity check FAILED for $file : R2 has $got bytes, expected $expect. NOT publishing snapshot.json (new nodes would get a corrupt/partial file). Re-run to retry the upload."
    }
    Say "  OK  $file  ($('{0:N0}' -f $got) bytes match)" 'Green'
}

# --- 3. Rebuild + upload snapshot.json ---------------------------------------
# -NoManifest: the archive(s) are now on R2, but we deliberately DON'T rebuild
# snapshot.json. Use this to stage a new chain.db without making it live, then
# publish a height-consistent pair later with -Component both.
$cur = $null
if ($NoManifest) {
    Write-Host ''
    Say '[3] Skipping snapshot.json (-NoManifest).' 'Yellow'
    Say '    The archive(s) are uploaded, but the LIVE manifest still points at the previous parts.' 'Yellow'
    Say '    Publish a consistent pair later with:  .\publish-snapshot.ps1 -Component both' 'Yellow'
} else {
    Step 3 'Rebuilding + uploading snapshot.json'
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $makeSnap -Component manifest -NonInteractive -FromPublish -BaseUrl $BaseUrl -OutDir $OutDir
    $manifest = Join-Path $OutDir 'snapshot.json'
    if (-not (Test-Path $manifest)) { throw 'snapshot.json was not produced.' }
    & rclone copyto $manifest "$remote/snapshot.json" --s3-no-check-bucket
    if ($LASTEXITCODE -ne 0) { throw "rclone upload of snapshot.json failed (exit $LASTEXITCODE)." }

    # --- 4. Verify it's live -------------------------------------------------
    Step 4 'Verifying the live manifest'
    try {
        $resp = Invoke-WebRequest ("$($BaseUrl.TrimEnd('/'))/snapshot.json") -UseBasicParsing -TimeoutSec 30
        $txt = $resp.Content; if ($txt -is [byte[]]) { $txt = [Text.Encoding]::UTF8.GetString($txt) }
        $txt = $txt.TrimStart([char]0xFEFF, [char]0xEF, [char]0xBB, [char]0xBF)   # strip BOM (U+FEFF or mojibake)
        $cur = $txt | ConvertFrom-Json
        Say ("  live: DigiByte height {0:N0} ({1}), chain.db height {2:N0}" -f [int]$cur.digibyte.height, $cur.digibyte.file, [int]$cur.chaindb.height) 'Green'
    } catch { Say "  WARNING: could not verify snapshot.json: $($_.Exception.Message)" 'Yellow' }

    # Confirm the EXACT path installers use: baseUrl + filename (the public URL,
    # not the rclone remote). Catches a public-URL/bucket mismatch or a wrong name.
    if ($cur) {
        foreach ($fn in @($cur.digibyte.file, $cur.chaindb.file)) {
            if (-not $fn) { continue }
            $furl = "$($BaseUrl.TrimEnd('/'))/$fn"
            try {
                $hr = Invoke-WebRequest $furl -Method Head -UseBasicParsing -TimeoutSec 30
                Say ("  reachable: $fn  (HTTP $([int]$hr.StatusCode))") 'Green'
            } catch {
                Say ("  WARNING: $fn is NOT reachable at $furl") 'Red'
                Say ("  Installers download from the public URL - check it maps to bucket '$Bucket'.") 'Red'
            }
        }
    }
}

# --- 5. Prune old local archives ---------------------------------------------
Step 5 "Pruning old local archives (keeping newest $KeepLocal of each kind)"
foreach ($pat in 'digibyte*.tar.gz','digiasset-chaindb*.tar.gz') {
    Get-ChildItem (Join-Path $OutDir $pat) -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending |
        Select-Object -Skip $KeepLocal | ForEach-Object { Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue; Say "  - removed $($_.Name)" 'Gray' }
}

# --- 6. Prune superseded archives from R2 (opt-in) ---------------------------
if ($PruneRemote -and $cur) {
    Step 6 "Pruning superseded archives from $remote"
    $keep = @($cur.digibyte.file, $cur.chaindb.file, 'snapshot.json', 'digibyte-part.json', 'chaindb-part.json')
    $listing = (& rclone lsf "$remote/" 2>$null)
    foreach ($f in $listing) {
        $name = $f.Trim().TrimEnd('/')
        if ($name -like '*.tar.gz' -and ($keep -notcontains $name)) {
            & rclone deletefile "$remote/$name" --s3-no-check-bucket 2>$null
            Say "  - deleted $name from R2" 'Gray'
        }
    }
}

Write-Host ''
Say '===================== SNAPSHOT PUBLISHED =====================' 'Green'
Say " Nodes will now fast-sync from the refreshed $remote/snapshot.json" 'White'
if ($runLog) { Say " Full log of this run: $runLog" 'Gray' }
try { Stop-Transcript | Out-Null } catch {}
