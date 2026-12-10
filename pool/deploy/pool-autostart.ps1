<#
.SYNOPSIS
    Make a DigiStamp POOL box come back by itself after every reboot: DigiByte,
    IPFS, the node, the pool server and the website, in that order - and keep the
    pool server running.

.DESCRIPTION
    Run it once on the pool box (it asks before changing anything):

      * checks Windows auto-login. DigiByte Core, IPFS Desktop and the node are
        desktop apps that start when the pool's user LOGS IN; without auto-login a
        reboot (Windows Update does them by itself) leaves everything down until
        someone signs in. It offers to open Microsoft's Sysinternals Autologon.
      * checks the node's start-up tasks (setup-digiasset.ps1) and the Caddy
        website task (setup-caddy.ps1) are in place.
      * replaces the old "DigiStampPool" logon task (start-digistamp.ps1, which
        gave DigiByte 5 minutes to start and then gave up without starting the
        pool) with a watchdog that runs for the whole session:
          1. waits - for as long as it takes - for DigiByte's RPC (a wallet that
             verifies its blocks after a reboot can take well over 5 minutes),
          2. waits for IPFS and the node (up to 10 minutes, then starts anyway),
          3. starts DigiAssetPoolServer.exe in its own window,
          4. checks the website (Caddy on 443) answers and restarts it if not,
          5. then checks every 30 s: a pool server that exits is started again,
             the website is restarted if it stops listening.
        If the node's own logon task did not bring DigiByte/IPFS/node up, it
        starts that task once. It stands aside while an update holds
        supervisor.pause (update-binaries, update-node, setup, stop-node).

    Log: <Root>\logs\pool-autostart.log

.PARAMETER Mode  Install (default) | Status (check only) | Run (the watchdog; used by the task)

.EXAMPLE
    iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/pool/deploy/pool-autostart.ps1 -OutFile "$env:TEMP\pool-autostart.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\pool-autostart.ps1"
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\pool-autostart.ps1 -Mode Status
#>
[CmdletBinding()]
param(
    [ValidateSet('Install', 'Status', 'Run')]
    [string]$Mode = 'Install',
    [string]$Root = $(if (Test-Path 'C:\DigiAssetWindows\config.cfg') { 'C:\DigiAssetWindows' } elseif (Test-Path 'C:\DigiAsset\config.cfg') { 'C:\DigiAsset' } else { 'C:\DigiAssetWindows' })
)
$ErrorActionPreference = 'Continue'
# IPFS (kubo) answers 403 Forbidden to a POST whose User-Agent starts with "Mozilla",
# and Windows PowerShell's default User-Agent does - so identify as this script.
$PSDefaultParameterValues['Invoke-RestMethod:UserAgent'] = 'DigiAssetWindows-scripts'
$PSDefaultParameterValues['Invoke-WebRequest:UserAgent'] = 'DigiAssetWindows-scripts'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ScriptVersion = '1.0.0'

$TaskName     = 'DigiStampPool'
$TaskNode     = 'DigiStampNode'       # setup-digiasset: DigiByte -> IPFS Desktop -> node, at logon
$TaskWallet   = 'DigiStampWallet'     # setup-digiasset: DigiByte wallet at logon
$TaskCaddy    = 'DigiStampCaddy'      # setup-caddy: the website, at boot
$PoolExe      = Join-Path $Root 'DigiAssetPoolServer.exe'
$Installed    = Join-Path $Root 'pool-autostart.ps1'
$PauseFile    = Join-Path $Root 'supervisor.pause'
$LogDir       = Join-Path $Root 'logs'
$LogFile      = Join-Path $LogDir 'pool-autostart.log'
$WinlogonKey  = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
$AutologonUrl = 'https://live.sysinternals.com/Autologon64.exe'

function Say($m, $c = 'Gray') { Write-Host $m -ForegroundColor $c }
function Log([string]$m, [string]$l = 'INFO') {
    try {
        if (-not (Test-Path $LogDir)) { New-Item -ItemType Directory -Force -Path $LogDir | Out-Null }
        if ((Test-Path $LogFile) -and (Get-Item $LogFile).Length -gt 5MB) { Move-Item $LogFile "$LogFile.old" -Force }
        Add-Content -Path $LogFile -Value ("{0} [{1}] {2}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $l, $m) -Encoding UTF8
    } catch {}
    if ($Mode -ne 'Run') { Say "  $m" $(switch ($l) { 'OK' { 'Green' } 'WARN' { 'Yellow' } 'ERROR' { 'Red' } default { 'Gray' } }) }
}
function Read-Cfg([string]$path) {
    $h = @{}
    if (Test-Path $path) {
        foreach ($line in Get-Content $path) {
            $t = $line.Trim()
            if ($t -eq '' -or $t.StartsWith('#')) { continue }
            $i = $t.IndexOf('=')
            if ($i -gt 0) { $h[$t.Substring(0, $i).Trim()] = $t.Substring($i + 1).Trim() }
        }
    }
    return $h
}

# --- Health checks ----------------------------------------------------------------
$cfg = Read-Cfg (Join-Path $Root 'config.cfg')
$RpcPort = 14022; if ($cfg['rpcport']) { try { $RpcPort = [int]$cfg['rpcport'] } catch {} }
$poolCfg = Read-Cfg (Join-Path $Root 'pool.cfg')
$PoolPort = 14028; if ($poolCfg['poolport']) { try { $PoolPort = [int]$poolCfg['poolport'] } catch {} }

function Test-Proc($name) { [bool](Get-Process $name -ErrorAction SilentlyContinue) }
function Test-Rpc {
    if (-not $cfg['rpcuser']) { return $false }
    try {
        $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
        $null = Invoke-RestMethod -Uri "http://127.0.0.1:$RpcPort" -Method Post -ContentType 'text/plain' -TimeoutSec 8 `
            -Headers @{ Authorization = "Basic $b64" } -Body '{"jsonrpc":"1.0","id":"pool-autostart","method":"getblockcount","params":[]}'
        return $true
    } catch { return $false }
}
function Test-Ipfs { try { $null = Invoke-RestMethod -Uri 'http://127.0.0.1:5001/api/v0/version' -Method Post -TimeoutSec 5; return $true } catch { return $false } }
function Test-PoolHttp { try { $null = Invoke-WebRequest -Uri "http://127.0.0.1:$PoolPort/nodes.json" -UseBasicParsing -TimeoutSec 8; return $true } catch { return $false } }
function Test-Listening([int]$p) { try { return [bool](Get-NetTCPConnection -LocalPort $p -State Listen -ErrorAction SilentlyContinue) } catch { return $false } }
# An update/stop holds supervisor.pause while it swaps files; one older than 6 h is a leftover.
function Test-Paused {
    try { $f = Get-Item -LiteralPath $PauseFile -ErrorAction Stop; return (((Get-Date) - $f.LastWriteTime).TotalHours -lt 6) } catch { return $false }
}
function Get-AutologonStatus($expectedUser) {
    $w = $null; try { $w = Get-ItemProperty -Path $WinlogonKey -ErrorAction Stop } catch {}
    $on = $w -and ("$($w.AutoAdminLogon)" -eq '1')
    $user = if ($w -and $w.DefaultUserName) { "$($w.DefaultUserName)" } else { '' }
    $problem = ''
    if (-not $on) { $problem = 'auto-login is OFF - after a reboot nothing starts until someone signs in.' }
    elseif (-not $user) { $problem = 'auto-login is on but no user name is set, so it signs no one in.' }
    elseif ($w.PSObject.Properties.Name -contains 'AutoLogonCount') { $problem = "auto-login turns itself off after $($w.AutoLogonCount) more logon(s) (AutoLogonCount)." }
    elseif ($expectedUser -and ("$user" -split '\\')[-1] -ne ("$expectedUser" -split '\\')[-1]) { $problem = "auto-login signs in '$user', but the pool's start-up belongs to '$expectedUser'." }
    return @{ Enabled = (-not $problem); User = $user; Problem = $problem }
}
# The account the node's logon tasks run as (the pool must start in the same session).
function Get-StackUser {
    foreach ($t in $TaskNode, $TaskWallet) {
        $task = Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue
        if ($task -and $task.Principal.UserId) { return "$($task.Principal.UserId)" }
    }
    return [Security.Principal.WindowsIdentity]::GetCurrent().Name
}

function Start-PoolServer {
    # -WindowStyle Normal: a visible dashboard even though this runs from a hidden task.
    Start-Process -FilePath $PoolExe -WorkingDirectory $Root -WindowStyle Normal
}
function Restart-Website {
    if (-not (Get-ScheduledTask -TaskName $TaskCaddy -ErrorAction SilentlyContinue)) { Log "website: task '$TaskCaddy' not found - run setup-caddy.ps1 once." 'ERROR'; return }
    try { Stop-ScheduledTask -TaskName $TaskCaddy -ErrorAction SilentlyContinue } catch {}
    Get-Process caddy -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
    try { Start-ScheduledTask -TaskName $TaskCaddy -ErrorAction Stop } catch { Log "website: could not start '$TaskCaddy': $($_.Exception.Message)" 'ERROR'; return }
    for ($i = 0; $i -lt 20 -and -not (Test-Listening 443); $i++) { Start-Sleep -Seconds 1 }
    if (Test-Listening 443) { Log 'website: Caddy restarted, 443 listening.' 'OK' } else { Log 'website: Caddy restarted but 443 is still not listening - run diagnose-website.ps1.' 'ERROR' }
}

# ==================================================================================
#  RUN - the watchdog (the DigiStampPool logon task)
# ==================================================================================
function Invoke-Run {
    $mutex = New-Object Threading.Mutex($false, 'Global\DigiStampPoolAutostart')
    try { if (-not $mutex.WaitOne(0)) { return } } catch [Threading.AbandonedMutexException] {}
    Log "===== pool watchdog started (v$ScriptVersion) - user $([Environment]::UserName), pool port $PoolPort =====" 'STEP'
    if (-not (Test-Path $PoolExe)) { Log "$PoolExe not found - nothing to start." 'ERROR'; return }

    $t0 = Get-Date
    $kicked = $false          # started the node's logon task (once per session)
    $rpcSince = $null         # when DigiByte's RPC first answered
    $poolGone = 0             # consecutive checks with no pool process
    $seenPool = $false        # the pool ran at some point this session (so a gap is a crash)
    $starts = @()             # pool starts, for crash-loop back-off
    $siteBad = 0; $siteFixedAt = [datetime]::MinValue
    $httpBadSince = $null
    $last = ''                # last "waiting for" line, logged on change only
    $beat = Get-Date

    while ($true) {
        if (Test-Paused) {
            if ($last -ne 'paused') { Log "paused: $((Get-Content $PauseFile -ErrorAction SilentlyContinue) -join ' ')" 'WARN'; $last = 'paused' }
            Start-Sleep -Seconds 30; continue
        }
        $rpc = Test-Rpc; $ipfs = Test-Ipfs; $node = Test-Proc 'DigiAssetWindows'; $pool = Test-Proc 'DigiAssetPoolServer'
        if ($rpc -and -not $rpcSince) { $rpcSince = Get-Date; Log ("DigiByte RPC answering ({0:N0} min after the watchdog started)." -f ((Get-Date) - $t0).TotalMinutes) 'OK' }
        if (-not $rpc) { $rpcSince = $null }

        # 1. Backstop for the node's own logon task, which starts DigiByte -> IPFS -> node.
        if (-not $kicked -and ((Get-Date) - $t0).TotalMinutes -ge 3 -and -not ($rpc -and $ipfs -and $node)) {
            $kicked = $true
            $nt = Get-ScheduledTask -TaskName $TaskNode -ErrorAction SilentlyContinue
            $running = (Test-Proc 'digibyte-qt') -or (Test-Proc 'digibyted')
            if (-not $nt) { Log "task '$TaskNode' is missing - DigiByte/IPFS/node have no auto-start. Fix: setup-digiasset.ps1 -Mode Repair" 'ERROR' }
            elseif ($nt.State -ne 'Running') {
                Log "the node's start-up task '$TaskNode' is not running (DigiByte $(if ($running) { 'running' } else { 'not running' }), IPFS $(if ($ipfs) { 'up' } else { 'down' }), node $(if ($node) { 'running' } else { 'not running' })) - starting it." 'WARN'
                try { Start-ScheduledTask -TaskName $TaskNode -ErrorAction Stop } catch { Log "could not start '$TaskNode': $($_.Exception.Message)" 'ERROR' }
            }
        }

        # 2. The pool server: after DigiByte, and after IPFS + node (or 10 min of waiting for them).
        if ($pool) { $poolGone = 0; $seenPool = $true }
        else {
            $poolGone++
            $waitedLong = $rpcSince -and ((Get-Date) - $rpcSince).TotalMinutes -ge 10
            $ready = $rpc -and (($ipfs -and $node) -or $waitedLong)
            if (-not $ready) {
                $need = @(); if (-not $rpc) { $need += 'DigiByte RPC' }; if (-not $ipfs) { $need += 'IPFS' }; if (-not $node) { $need += 'the node' }
                $w = "pool server waiting for: $($need -join ', ')"
                if ($w -ne $last) { Log $w; $last = $w }
            } else {
                $starts = @($starts | Where-Object { ((Get-Date) - $_).TotalMinutes -lt 30 })
                if ($starts.Count -ge 5) {
                    if ($last -ne 'backoff') { Log 'the pool server exited 5 times in 30 minutes - pausing restarts until the oldest of those is 30 minutes old. Check its window/log for the error.' 'ERROR'; $last = 'backoff' }
                } elseif (-not $seenPool -or $poolGone -ge 2) {
                    # A crash is confirmed on a 2nd check, so a script that restarts it itself (add-peer) is not raced.
                    if (-not ($ipfs -and $node)) { Log 'starting the pool server without IPFS/the node after waiting 10 minutes for them.' 'WARN' }
                    Log $(if ($seenPool) { 'pool server is not running - starting it again.' } else { 'starting the pool server.' }) $(if ($seenPool) { 'WARN' } else { 'OK' })
                    try { Start-PoolServer; $starts += Get-Date; $seenPool = $true; $poolGone = 0; $last = 'pool server started' } catch { Log "could not start the pool server: $($_.Exception.Message)" 'ERROR' }
                    $httpBadSince = $null
                }
            }
        }

        # 3. Pool API + website, once the pool is up.
        if ($pool) {
            if (Test-PoolHttp) {
                if ($httpBadSince -and ((Get-Date) - $httpBadSince).TotalMinutes -ge 5) { Log "pool API answering again on 127.0.0.1:$PoolPort." 'OK' }
                elseif (-not $httpBadSince -and $last -eq 'pool server started') { Log "pool API answering on 127.0.0.1:$PoolPort." 'OK'; $last = 'pool up' }
                $httpBadSince = $null
                if (Test-Listening 443) { $siteBad = 0 }
                elseif (++$siteBad -ge 2 -and ((Get-Date) - $siteFixedAt).TotalMinutes -ge 5) {
                    Log 'website: nothing listening on 443 - restarting Caddy.' 'WARN'
                    Restart-Website; $siteFixedAt = Get-Date; $siteBad = 0
                }
            } else {
                if (-not $httpBadSince) { $httpBadSince = Get-Date }
                elseif (((Get-Date) - $httpBadSince).TotalMinutes -ge 5 -and $last -ne 'http') { Log "the pool server is running but its API on 127.0.0.1:$PoolPort has not answered for 5 minutes - check its window." 'WARN'; $last = 'http' }
            }
        }

        if (((Get-Date) - $beat).TotalHours -ge 6) {
            $beat = Get-Date
            Log "heartbeat: DigiByte $(if ($rpc) { 'OK' } else { 'DOWN' }), IPFS $(if ($ipfs) { 'OK' } else { 'DOWN' }), node $(if ($node) { 'OK' } else { 'DOWN' }), pool $(if ($pool) { 'OK' } else { 'DOWN' }), website $(if (Test-Listening 443) { 'OK' } else { 'DOWN' })"
        }
        Start-Sleep -Seconds 30
    }
}

# ==================================================================================
#  STATUS - what would happen at the next reboot, and what is running now
# ==================================================================================
function Show-Status {
    $user = Get-StackUser
    Say ''
    Say "=== Pool auto-start status  (pool-autostart v$ScriptVersion) ===" 'Cyan'
    try {
        $boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
        $logon = (Get-Process explorer -IncludeUserName -ErrorAction SilentlyContinue | Sort-Object StartTime | Select-Object -First 1).StartTime
        Say ("  Last boot          : {0:yyyy-MM-dd HH:mm}" -f $boot) 'White'
        if ($logon) {
            $gap = ($logon - $boot).TotalMinutes
            Say ("  Desktop signed in  : {0:yyyy-MM-dd HH:mm}  ({1:N0} min after boot)" -f $logon, $gap) $(if ($gap -gt 10) { 'Yellow' } else { 'White' })
        }
    } catch {}
    $al = Get-AutologonStatus $user
    if ($al.Enabled) { Say "  [OK]   Auto-login       - signs in $($al.User) after every reboot" 'Green' } else { Say "  [FAIL] Auto-login       - $($al.Problem)" 'Red' }
    foreach ($t in @(@{ n = $TaskWallet; d = 'DigiByte wallet at logon' }, @{ n = $TaskNode; d = 'DigiByte -> IPFS -> node at logon' }, @{ n = $TaskName; d = 'pool watchdog at logon' }, @{ n = $TaskCaddy; d = 'website at boot' })) {
        $task = Get-ScheduledTask -TaskName $t.n -ErrorAction SilentlyContinue
        if (-not $task) { Say ("  [FAIL] {0,-16} - missing ({1})" -f $t.n, $t.d) 'Red'; continue }
        $isWatchdog = ($t.n -ne $TaskName) -or ("$($task.Actions[0].Arguments)" -match 'pool-autostart')
        if ($task.State -eq 'Disabled') { Say ("  [FAIL] {0,-16} - DISABLED ({1})" -f $t.n, $t.d) 'Red' }
        elseif (-not $isWatchdog) { Say ("  [WARN] {0,-16} - still the old start-digistamp task (gives up after 5 min) - run this script to replace it" -f $t.n) 'Yellow' }
        else { Say ("  [OK]   {0,-16} - {1} ({2})" -f $t.n, $t.d, $task.State) 'Green' }
    }
    $rows = @(
        @{ n = 'DigiByte RPC';  ok = (Test-Rpc) },
        @{ n = 'IPFS API';      ok = (Test-Ipfs) },
        @{ n = 'Node';          ok = (Test-Proc 'DigiAssetWindows') },
        @{ n = 'Pool server';   ok = (Test-Proc 'DigiAssetPoolServer') },
        @{ n = "Pool API :$PoolPort"; ok = (Test-PoolHttp) },
        @{ n = 'Website :443';  ok = (Test-Listening 443) })
    foreach ($r in $rows) { if ($r.ok) { Say ("  [OK]   {0,-16} - up" -f $r.n) 'Green' } else { Say ("  [DOWN] {0,-16}" -f $r.n) 'Yellow' } }
    if (Test-Path $LogFile) { Say ''; Say "  Last watchdog log lines ($LogFile):" 'Gray'; Get-Content $LogFile -Tail 8 | ForEach-Object { Say "    $_" 'DarkGray' } }
    Say ''
}

# ==================================================================================
#  INSTALL
# ==================================================================================
function Ask([string]$q, [bool]$def) {
    $s = if ($def) { '(Y/n)' } else { '(y/N)' }
    $a = ''; try { $a = Read-Host "$q $s" } catch { return $def }
    if ([string]::IsNullOrWhiteSpace($a)) { return $def }
    return ($a -match '^[Yy]')
}
function Invoke-Install {
    Say '==============================================================' 'Cyan'
    Say " DigiStamp pool - start by itself after every reboot  (v$ScriptVersion)" 'Cyan'
    Say '==============================================================' 'Cyan'
    Say " Pool folder: $Root" 'Gray'
    if (-not (Test-Path $PoolExe)) { Say "  $PoolExe not found - this is not a pool box (pass -Root if the pool lives elsewhere)." 'Red'; return }
    if (-not $cfg['rpcuser']) { Say "  config.cfg has no rpcuser - the watchdog cannot see DigiByte. Check $Root\config.cfg." 'Yellow' }
    $user = Get-StackUser
    Say " Runs as    : $user (the account the node's start-up tasks use)" 'Gray'
    Say ''

    # 1. Auto-login --------------------------------------------------------------
    Say '1) Windows auto-login' 'White'
    $al = Get-AutologonStatus $user
    if ($al.Enabled) { Say "   on - $($al.User) is signed in after every reboot." 'Green' }
    else {
        Say "   $($al.Problem)" 'Yellow'
        Say '   DigiByte Core, IPFS Desktop, the node and the pool are desktop apps that start' 'Gray'
        Say '   when this user signs in. Windows Update reboots by itself, so without auto-login' 'Gray'
        Say '   the pool stays down until someone signs in. Microsoft''s Sysinternals Autologon' 'Gray'
        Say '   stores the password encrypted by Windows (this script never sees it).' 'Gray'
        if (Ask '   Open Autologon now?' $true) {
            $exe = Join-Path $env:TEMP 'Autologon64.exe'
            try { Invoke-WebRequest -Uri $AutologonUrl -OutFile $exe -UseBasicParsing -TimeoutSec 60 } catch { Say "   could not download Autologon: $($_.Exception.Message)" 'Red' }
            if (Test-Path $exe) {
                $sig = Get-AuthenticodeSignature -FilePath $exe
                if ($sig.Status -ne 'Valid' -or "$($sig.SignerCertificate.Subject)" -notmatch 'O=Microsoft Corporation') { Remove-Item $exe -Force -ErrorAction SilentlyContinue; Say "   the download is not signed by Microsoft ($($sig.Status)) - not running it." 'Red' }
                else {
                    Say "   In Autologon: check Username is $(("$user" -split '\\')[-1]), type the Windows password, click Enable, close it." 'White'
                    Start-Process -FilePath $exe -ArgumentList '-accepteula' -Wait
                    $al = Get-AutologonStatus $user
                    if ($al.Enabled) { Say "   auto-login is on for $($al.User)." 'Green' } else { Say "   still not on: $($al.Problem)" 'Yellow' }
                }
            }
        }
    }

    # 2. The node's start-up tasks + the website ----------------------------------
    Say ''
    Say '2) Start-up tasks for DigiByte, IPFS, the node and the website' 'White'
    foreach ($t in $TaskWallet, $TaskNode) {
        $task = Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue
        if (-not $task) { Say "   [FAIL] '$t' is missing. Fix it with: setup-digiasset.ps1 -Mode Repair" 'Red' }
        elseif ($task.State -eq 'Disabled') {
            if (Ask "   '$t' is DISABLED, so it does not run at logon. Enable it?" $true) { Enable-ScheduledTask -TaskName $t | Out-Null; Say "   enabled '$t'." 'Green' }
        } else { Say "   [OK] '$t'" 'Green' }
    }
    $ct = Get-ScheduledTask -TaskName $TaskCaddy -ErrorAction SilentlyContinue
    if (-not $ct) { Say "   [FAIL] '$TaskCaddy' (the website) is missing - run setup-caddy.ps1 once." 'Red' }
    elseif (-not @($ct.Triggers | Where-Object { $_.CimClass.CimClassName -eq 'MSFT_TaskBootTrigger' }).Count) { Say "   [WARN] '$TaskCaddy' does not start at boot - re-run setup-caddy.ps1 once." 'Yellow' }
    elseif ($ct.State -eq 'Disabled') {
        if (Ask "   '$TaskCaddy' is DISABLED. Enable it?" $true) { Enable-ScheduledTask -TaskName $TaskCaddy | Out-Null; Say "   enabled '$TaskCaddy'." 'Green' }
    } else { Say "   [OK] '$TaskCaddy' (at boot)" 'Green' }

    # 3. The watchdog task ----------------------------------------------------------
    Say ''
    Say "3) Pool watchdog task '$TaskName'" 'White'
    $old = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($old -and "$($old.Actions[0].Arguments)" -notmatch 'pool-autostart') { Say '   replaces the old one (start-digistamp.ps1 at logon, which gave up after 5 minutes).' 'Gray' }
    if (-not (Ask "   Install it (starts the pool in order after every sign-in and restarts it if it stops)?" $true)) { Say '   Nothing changed.' 'Yellow'; return }
    if ($PSCommandPath -and ((Resolve-Path $PSCommandPath).Path -ne $Installed)) { Copy-Item -LiteralPath $PSCommandPath -Destination $Installed -Force }
    $arg = "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$Installed`" -Mode Run -Root `"$Root`""
    $action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $arg -WorkingDirectory $Root
    # At logon, plus every 5 minutes as a backstop in case the watchdog itself ends
    # (a second copy exits at once - only one runs).
    $triggers = @(
        (New-ScheduledTaskTrigger -AtLogOn -User $user),
        (New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(1) -RepetitionInterval (New-TimeSpan -Minutes 5) -RepetitionDuration (New-TimeSpan -Days 3650)))
    $principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
        -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1)
    try {
        Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $triggers -Principal $principal -Settings $settings `
            -Description 'DigiStamp pool watchdog (pool-autostart.ps1): starts DigiAssetPoolServer after DigiByte, IPFS and the node, and keeps it and the website up.' -Force | Out-Null
        Log "installed the '$TaskName' watchdog task (runs $Installed as $user)." 'OK'
    } catch { Say "   could not register the task: $($_.Exception.Message)" 'Red'; return }

    # 4. Start it now -----------------------------------------------------------------
    Say ''
    Say '4) Starting the watchdog now' 'White'
    try { Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue; Start-Sleep -Seconds 2; Start-ScheduledTask -TaskName $TaskName } catch {}
    Say '   It starts the pool server as soon as DigiByte, IPFS and the node are up (or 10 minutes' 'Gray'
    Say '   after DigiByte, if IPFS/the node are not), and checks it every 30 seconds.' 'Gray'
    Start-Sleep -Seconds 10
    Show-Status
    Say 'After a reboot, check with:' 'Gray'
    Say "  powershell -ExecutionPolicy Bypass -File $Installed -Mode Status" 'White'
}

# ==================================================================================
if ($Mode -eq 'Run') { Invoke-Run; return }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) { Start-Process powershell.exe -Verb RunAs -ArgumentList "-NoExit -NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Mode $Mode -Root `"$Root`""; return }
    throw 'Run this in an Administrator PowerShell.'
}
if ($Mode -eq 'Status') { Show-Status } else { Invoke-Install }
