<#
.SYNOPSIS
    Install, configure, and fast-seed a DigiByte Core wallet on Windows - and
    nothing else. No IPFS, no DigiAsset node, no pool.

    Does the whole job in one pass:
      1. Downloads + silently installs DigiByte Core (pinned 9.26.7).
      2. Writes a complete digibyte.conf (full public service node, or -Lean).
      3. Seeds the blockchain from a pre-synced snapshot, so the wallet syncs
         only the recent delta instead of days/weeks from scratch.
      4. Opens the local firewall for P2P 12024 and tries a UPnP router forward.
      5. Starts the wallet, creates a wallet file, and offers to encrypt it.

    This is the DigiByte half of setup-digiasset.ps1, extracted to stand alone.
    If you want the FULL DigiAsset node stack (DigiByte + IPFS + the node and
    its dashboard), run setup-digiasset.ps1 instead - not this.

.DESCRIPTION
    Seeding is the point. A DigiByte chain sync from genesis takes days; the
    snapshot is a verified tarball of an already-synced blocks/ + chainstate/
    (+ indexes/), so the wallet starts near the tip. The download is resumable
    and SHA256-verified, and every failure path falls back to a normal sync
    rather than leaving you with a broken data directory.

    Re-running is safe. Anything already done is skipped: an existing
    digibyte.conf is topped up (never overwritten, so your RPC password
    survives), and an existing blocks/ folder means the snapshot is left alone.

.PARAMETER DigiByteDir     Install directory. Default C:\DigiByte.
                           Must contain NO spaces (see the NSIS note below).
.PARAMETER DataDir         Blockchain data directory. Default <DigiByteDir>\Data.
                           Pass "$env:APPDATA\DigiByte" for the stock layout.
.PARAMETER DigiByteVersion Version to install. Default 9.26.7. If that tag isn't
                           published, falls back to the current latest release.
.PARAMETER SnapshotUrl     snapshot.json manifest. Defaults to the official feed.
.PARAMETER SkipSeed        Install + configure only; sync normally from genesis.
.PARAMETER Lean            Skip the OPTIONAL service indexes (coinstatsindex,
                           block/bloom filters, digidollar stats) to save disk
                           and CPU. txindex stays on either way.
.PARAMETER Headless        Run digibyted (no window) instead of the digibyte-qt
                           GUI wallet.
.PARAMETER NoStartOnLogon  Install it, but don't auto-start DigiByte at logon.
.PARAMETER NoUpnp          Skip the automatic router port-forward attempt.
.PARAMETER NoEncryptPrompt Don't offer to encrypt the wallet.
.PARAMETER Force           Non-interactive: assume yes, never prompt.

.EXAMPLE
    # Interactive, everything default (C:\DigiByte, seeded, GUI wallet):
    powershell -ExecutionPolicy Bypass -File .\install-digibyte.ps1

.EXAMPLE
    # Stock DigiByte Core data location, unattended:
    powershell -ExecutionPolicy Bypass -File .\install-digibyte.ps1 -DataDir "$env:APPDATA\DigiByte" -Force

.EXAMPLE
    # Headless lean node, no snapshot, no auto-start:
    powershell -ExecutionPolicy Bypass -File .\install-digibyte.ps1 -Headless -Lean -SkipSeed -NoStartOnLogon -Force

.NOTES
    Needs Administrator (it installs software, writes firewall rules, and
    registers a scheduled task) - it relaunches itself elevated if needed.
    Seeding needs tar.exe (Windows 10 1803+ / Windows 11).
#>
[CmdletBinding()]
param(
    [string]$DigiByteDir     = 'C:\DigiByte',
    [string]$DataDir         = '',
    [string]$DigiByteVersion = '9.26.7',
    [string]$SnapshotUrl     = 'https://pub-bd3f441e6b464d499ba583016accfa01.r2.dev/snapshot.json',
    [switch]$SkipSeed,
    [switch]$Lean,
    [switch]$Headless,
    [switch]$NoStartOnLogon,
    [switch]$NoUpnp,
    [switch]$NoEncryptPrompt,
    [switch]$Force,
    # Run by Programs and Features ("DigiByte Wallet Setup" > Uninstall): removes what
    # this script added. The wallet and blockchain are always kept unless asked.
    [switch]$Uninstall,
    # Run by Start > DigiByte Wallet Tools > Back up wallet.
    [switch]$BackupWallet
)

$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$SCRIPT_VERSION = '1.15.0'

# Did the caller pick a data directory, or are we defaulting? Captured BEFORE we
# elevate so the answer survives the UAC relaunch (we only forward -DataDir when
# it was actually set).
$DataDirExplicit = -not [string]::IsNullOrWhiteSpace($DataDir)
if (-not $DataDirExplicit) { $DataDir = Join-Path $DigiByteDir 'Data' }

$DgbConf   = Join-Path $DigiByteDir 'digibyte.conf'   # conf lives beside Data, not inside it
$DgbData   = $DataDir   # same name as in setup-digiasset.ps1, for the shared DigiByte-launch helpers
$LogDir    = Join-Path $DigiByteDir 'logs'
$LogFile   = Join-Path $LogDir      'install-digibyte.log'
$Tmp       = Join-Path $env:TEMP    'digibyte-install'
$TaskWallet = 'DigiByteWallet'      # logon auto-start task
$RpcPort   = 14022
# A DigiAsset for Windows node on this PC (setup-digiasset.ps1) runs a supervisor
# that restarts DigiByte whenever it is not running, unless this file exists and is
# under 6h old. Seeding holds it (see Restore-Snapshot).
$SupervisorPause = 'C:\DigiAssetWindows\supervisor.pause'

# Node service level, read by Write-DigiByteConf.
$script:LeanNode = [bool]$Lean

# ---------------------------------------------------------------------------
#  Logging
# ---------------------------------------------------------------------------
function Ensure-Dir($p) { if ($p -and -not (Test-Path $p)) { New-Item -ItemType Directory -Force -Path $p | Out-Null } }

function Log {
    param([string]$Message, [string]$Level = 'INFO')
    try {
        Ensure-Dir $LogDir
        if ((Test-Path $LogFile) -and ((Get-Item $LogFile).Length -gt 1MB)) {
            Copy-Item $LogFile "$LogFile.1" -Force -ErrorAction SilentlyContinue
            Clear-Content $LogFile -ErrorAction SilentlyContinue
        }
        Add-Content -Path $LogFile -Encoding UTF8 `
            -Value ('{0}  [{1}] {2}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $Level, $Message)
    } catch {}
    $color = switch ($Level) { 'ERROR' {'Red'} 'WARN' {'Yellow'} 'OK' {'Green'} 'STEP' {'Cyan'} default {'Gray'} }
    Write-Host $Message -ForegroundColor $color
}
function Step($n, $msg) { Log ("[$n] $msg") 'STEP' }

# Ask a yes/no question. Under -Force (or a non-interactive host) it answers
# $default without blocking, so unattended runs never hang on a prompt.
function Confirm-Step([string]$prompt, [bool]$default = $true) {
    if ($Force -or -not [Environment]::UserInteractive) { return $default }
    $suffix = if ($default) { '(Y/n)' } else { '(y/N)' }
    $ans = Read-Host "$prompt $suffix"
    if ([string]::IsNullOrWhiteSpace($ans)) { return $default }
    return ($ans -match '^[Yy]')
}

# ---------------------------------------------------------------------------
#  Small helpers
# ---------------------------------------------------------------------------
function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Invoke-GitHubApi($url) {
    return Invoke-RestMethod -Uri $url -TimeoutSec 30 -Headers @{
        'User-Agent' = 'digibyte-install'
        'Accept'     = 'application/vnd.github+json'
    }
}

# Download with retries. Returns $true on success.
function Get-File($url, $outFile, [int]$tries = 3) {
    Ensure-Dir (Split-Path -Parent $outFile)
    for ($i = 1; $i -le $tries; $i++) {
        try {
            Invoke-WebRequest -Uri $url -OutFile $outFile -UseBasicParsing -TimeoutSec 300
            if ((Test-Path $outFile) -and (Get-Item $outFile).Length -gt 0) { return $true }
        } catch {
            Log ("download attempt $i/$tries failed for $url : $($_.Exception.Message)") 'WARN'
        }
        Start-Sleep -Seconds (3 * $i)
    }
    return $false
}

# Lock digibyte.conf (it holds the RPC password) down to SYSTEM + Administrators,
# so a standard local user can't read the credentials out of it.
function Protect-SecretFile($path) {
    if (-not (Test-Path $path)) { return }
    try {
        # SIDs (not names) so this holds on non-English Windows:
        #   *S-1-5-18 = SYSTEM, *S-1-5-32-544 = Administrators.
        # Administrators alone was not enough: with UAC an admin's Notepad - and a
        # DigiByte-Qt opened from a shortcut - run unelevated, so they could neither
        # save the file nor read it. The node's own user gets Modify; other local
        # accounts still can't read the RPC password.
        $grant = @('*S-1-5-18:(F)', '*S-1-5-32-544:(F)')
        foreach ($sid in (Get-NodeOwnerSids)) { $grant += "*${sid}:(M)" }
        icacls $path /inheritance:r /grant:r @grant 2>&1 | Out-Null
    } catch { Log "  (could not restrict permissions on $path)" 'WARN' }
}

# The people who run this node: the account recorded at install, whoever is signed in
# at the console, and whoever runs this script (unless that is SYSTEM). Local and
# domain user SIDs only.
function Get-NodeOwnerSids {
    $names = @()
    if (Get-Command Read-State -ErrorAction SilentlyContinue) { try { $names += (Read-State).user } catch {} }
    try { $names += (Get-CimInstance Win32_ComputerSystem -ErrorAction Stop).UserName } catch {}
    $sids = @([Security.Principal.WindowsIdentity]::GetCurrent().User.Value)
    foreach ($n in ($names | Where-Object { $_ })) {
        try { $sids += ([Security.Principal.NTAccount]$n).Translate([Security.Principal.SecurityIdentifier]).Value } catch {}
    }
    return @($sids | Where-Object { $_ -like 'S-1-5-21-*' } | Select-Object -Unique)
}

# DigiByte-Qt must find our data folder and settings however it is started: the logon
# task, a shortcut, or digibyte-qt.exe double-clicked. Started bare, it used
# %APPDATA%\DigiByte, showed "Welcome" and offered to download the whole chain.
#   - A digibyte.conf in the data folder that only includes ours: DigiByte reads the
#     data folder's conf by itself, so a launch with just -datadir gets our settings.
#   - Every user's DigiByte-Qt "strDataDir" set to our data folder, which is what a
#     launch with no -datadir at all uses.
# With that file in place, launches pass -datadir only: -conf pointing at another file
# than the data folder's own is a startup error ("digibyte.conf ... is ignored").
function Get-DgbQtArgs {
    if (Test-Path (Join-Path $DgbData 'digibyte.conf')) { return "-datadir=$DgbData" }
    return "-datadir=$DgbData -conf=$DgbConf"
}

function Ensure-DataDirConf {
    if (-not (Test-Path $DgbConf)) { return }
    $stub = Join-Path $DgbData 'digibyte.conf'
    if (Test-Path $stub) {
        $txt = Get-Content $stub -Raw -ErrorAction SilentlyContinue
        if ($txt -notmatch '(?m)^\s*includeconf\s*=') { Log "  note: $stub is a full config of its own, so DigiByte uses it and NOT $DgbConf." 'WARN' }
        return
    }
    try {
        Ensure-Dir $DgbData
        Set-Content -Path $stub -Encoding ASCII -Value @(
            '# DigiByte reads this file because it is in its data folder. It only points at the',
            "# real settings - edit $DgbConf (not this file), then restart DigiByte.",
            '# Written by DigiAsset for Windows, so DigiByte gets them however it is started.',
            "includeconf=$DgbConf")
        Log "  + $stub (includeconf=$DgbConf)" 'OK'
    } catch { Log "  (could not write $stub : $($_.Exception.Message))" 'WARN' }
}

function Set-DigiByteQtDataDir {
    if (-not (Test-Path $DgbData)) { return }
    foreach ($h in @(Get-ChildItem Registry::HKEY_USERS -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^S-1-5-21-[\d-]+$' })) {
        try {
            $k = "Registry::HKEY_USERS\$($h.PSChildName)\Software\DigiByte\DigiByte-Qt"
            $cur = (Get-ItemProperty $k -Name strDataDir -ErrorAction SilentlyContinue).strDataDir
            if ($cur -eq $DgbData) { continue }
            if (-not (Test-Path $k)) { New-Item $k -Force | Out-Null }   # only when missing: -Force on an existing key wipes its values
            Set-ItemProperty $k -Name strDataDir -Value $DgbData
            $who = try { ([Security.Principal.SecurityIdentifier]$h.PSChildName).Translate([Security.Principal.NTAccount]).Value } catch { $h.PSChildName }
            if ($cur) { Log "  DigiByte-Qt data folder for $who : $cur -> $DgbData (the old folder is no longer used and can be deleted)" 'OK' }
            else      { Log "  DigiByte-Qt data folder for $who : $DgbData" 'OK' }
        } catch { Log "  (could not set the DigiByte-Qt data folder for $($h.PSChildName): $($_.Exception.Message))" 'WARN' }
    }
}

# Start-up tasks registered before the data folder had its own digibyte.conf start
# DigiByte with -conf=<ours>, which that file now makes a startup error. Drop it.
function Update-DigiByteTaskArgs {
    if (-not (Test-Path (Join-Path $DgbData 'digibyte.conf'))) { return }
    $pat = '\s+-conf=(["'']?)' + [regex]::Escape($DgbConf) + '\1'
    foreach ($t in @(Get-ScheduledTask -TaskPath '\' -ErrorAction SilentlyContinue)) {
        $acts = @($t.Actions); $hit = $false
        foreach ($a in $acts) {
            if ("$($a.Execute) $($a.Arguments)" -notmatch 'digibyte') { continue }
            $new = $a.Arguments -replace $pat, ''
            if ($new -ne $a.Arguments) { $a.Arguments = $new; $hit = $true }
        }
        if (-not $hit) { continue }
        try { Set-ScheduledTask -TaskName $t.TaskName -TaskPath $t.TaskPath -Action $acts -ErrorAction Stop | Out-Null; Log "  start-up task '$($t.TaskName)' now starts DigiByte with -datadir only." 'OK' }
        catch { Log "  (could not update start-up task '$($t.TaskName)': $($_.Exception.Message))" 'WARN' }
    }
}

# Everything above, for a new install and (from maintenance / -Mode Repair) for one
# installed before it existed.
function Repair-DigiByteLaunch {
    Protect-SecretFile $DgbConf
    Ensure-DataDirConf
    Set-DigiByteQtDataDir
    Update-DigiByteTaskArgs
    Set-DigiByteShortcuts
}

# Parse a "key=value" config file into a hashtable (ignores comments/blanks).
function Read-Conf([string]$path) {
    $h = @{}
    if (Test-Path $path) {
        $other = $false
        foreach ($line in Get-Content $path) {
            $t = $line.Trim()
            if ($t -eq '' -or $t.StartsWith('#')) { continue }
            # digibyte.conf: a [test] / [regtest] / [signet] section holds another network's
            # settings, so it must not override the mainnet value read above it
            if ($t -match '^\[(.*)\]$') { $other = ($Matches[1].Trim() -ne 'main'); continue }
            if ($other) { continue }
            $i = $t.IndexOf('=')
            if ($i -gt 0) { $h[$t.Substring(0,$i).Trim()] = $t.Substring($i+1).Trim() }
        }
    }
    return $h
}

function New-Password([int]$len = 32) {
    # Cryptographically-strong RPC password. Alphanumeric only: DigiByte forbids
    # '@' in rpcuser/rpcpassword, and symbols can trip the key=value config
    # parsing on both sides. 62-char alphabet x 32 => ~190 bits of entropy.
    $chars = foreach ($c in (48..57)+(65..90)+(97..122)) { [char]$c }   # 0-9 A-Z a-z
    $bytes = New-Object 'System.Byte[]' $len
    $rng = New-Object System.Security.Cryptography.RNGCryptoServiceProvider
    try { $rng.GetBytes($bytes) } finally { $rng.Dispose() }
    -join ($bytes | ForEach-Object { $chars[$_ % $chars.Count] })
}

function Test-ProcRunning($name) { return [bool](Get-Process $name -ErrorAction SilentlyContinue) }

# This PC's primary LAN IPv4 - the address a router port-forward points AT.
function Get-LocalIPv4 {
    try {
        $c = Get-NetIPConfiguration -ErrorAction Stop | Where-Object { $_.IPv4DefaultGateway -and $_.IPv4Address } | Select-Object -First 1
        if ($c) { return ($c.IPv4Address | Select-Object -First 1).IPAddress }
    } catch {}
    try {
        $ip = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop |
              Where-Object { $_.IPAddress -notlike '127.*' -and $_.IPAddress -notlike '169.254.*' } |
              Select-Object -First 1
        if ($ip) { return $ip.IPAddress }
    } catch {}
    return $null
}

# ---------------------------------------------------------------------------
#  Firewall / router
# ---------------------------------------------------------------------------
function Open-Port($name, $proto, $port) {
    if (-not (Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -DisplayName $name -Direction Inbound -Action Allow -Protocol $proto -LocalPort $port | Out-Null
        Log "  + firewall: allowed inbound $proto $port"
    }
}

# Pre-authorize an app in Windows Firewall so Windows does NOT pop the "Do you
# want to allow this app?" dialog the first time DigiByte listens.
function Add-ProgramAllowRule($name, $exePath) {
    if (-not $exePath -or -not (Test-Path $exePath)) { return }
    try { $exePath = (Resolve-Path -LiteralPath $exePath).Path } catch {}
    $disp = "DigiByte allow $name"
    $existing = Get-NetFirewallRule -DisplayName $disp -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($existing) {
        # A DigiByte Core upgrade moves the exe, and a rule still pointing at the OLD
        # path authorizes nothing - Windows prompts again for the new binary while the
        # name check above says "already done". Compare the path, not just the name.
        $current = ''
        try { $current = ($existing | Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue).Program } catch {}
        if ($current -and ($current -ieq $exePath)) { return }
        try { Remove-NetFirewallRule -DisplayName $disp -ErrorAction Stop } catch {}
        Log "  firewall: $name moved - refreshing its allow rule"
    }
    try {
        New-NetFirewallRule -DisplayName $disp -Direction Inbound -Action Allow -Program $exePath -Profile Any -ErrorAction Stop | Out-Null
        Log "  + firewall: pre-authorized $name (no popup)"
    } catch { Log "  (could not pre-authorize $name in firewall: $($_.Exception.Message))" 'WARN' }
}

# Best-effort router port-forward via UPnP (IGD) for P2P 12024, so this node can
# accept INBOUND peers instead of only making outbound connections. If UPnP is
# off/unsupported it just no-ops - DigiByte's own upnp=1 also tries on its own.
function Invoke-UpnpForward {
    $ip = Get-LocalIPv4
    if (-not $ip) { Log '  UPnP: could not determine this PC''s LAN IP - skipping.' 'WARN'; return $false }
    try {
        $nat = New-Object -ComObject HNetCfg.NATUPnP
        $col = $nat.StaticPortMappingCollection
        if ($null -eq $col) { Log '  UPnP: no UPnP router found (enable UPnP on the router, or forward 12024 manually).' 'WARN'; return $false }
        try {
            $col.Add(12024, 'TCP', 12024, $ip, $true, 'DigiByte P2P') | Out-Null
            Log ("  UPnP: mapped TCP 12024 -> {0}" -f $ip) 'OK'
            return $true
        } catch {
            Log '  UPnP: router refused TCP 12024 (forward it manually).' 'WARN'
            return $false
        }
    } catch {
        Log '  UPnP: not available on this network - forward TCP 12024 manually.' 'WARN'
        return $false
    }
}

# ---------------------------------------------------------------------------
#  DigiByte install
# ---------------------------------------------------------------------------
function Resolve-DigiByteAsset($tag) {
    # DigiByte ships a win64 NSIS installer (...-win64-setup.exe), not a zip.
    # tag like "v9.26.5"; returns @{ url; name; ver }
    $rel = $null
    try { $rel = Invoke-GitHubApi "https://api.github.com/repos/DigiByte-Core/digibyte/releases/tags/$tag" } catch {}
    if ($rel) {
        $a = $rel.assets | Where-Object { $_.name -match 'win64-setup\.exe$' } | Select-Object -First 1
        if (-not $a) { $a = $rel.assets | Where-Object { $_.name -match 'win64.*\.exe$' } | Select-Object -First 1 }
        if ($a) {
            $sha = ''; if ($a.digest -match '^sha256:([0-9a-fA-F]{64})$') { $sha = $Matches[1].ToLower() }
            return @{ url = $a.browser_download_url; name = $a.name; ver = $tag.TrimStart('v'); sha256 = $sha }
        }
    }
    $v = $tag.TrimStart('v')
    return @{ url = "https://github.com/DigiByte-Core/digibyte/releases/download/$tag/digibyte-$v-win64-setup.exe"; name = "digibyte-$v-win64-setup.exe"; ver = $v }
}

function Get-DigiByteLatestTag {
    try { return (Invoke-GitHubApi 'https://api.github.com/repos/DigiByte-Core/digibyte/releases/latest').tag_name } catch { return '' }
}

# Does this tag actually have a downloadable win64 installer? Used to fall back
# to the current latest when the pinned version isn't published (yet).
function Test-TagPublished($tag) {
    try { $rel = Invoke-GitHubApi "https://api.github.com/repos/DigiByte-Core/digibyte/releases/tags/$tag"; return [bool]$rel } catch { return $false }
}

function Get-Digibyted {
    $found = Get-ChildItem $DigiByteDir -Recurse -Filter 'digibyted.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { return $found.FullName }
    return (Join-Path $DigiByteDir 'daemon\digibyted.exe')
}
function Get-DigiByteQt {
    $found = Get-ChildItem $DigiByteDir -Recurse -Filter 'digibyte-qt.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { return $found.FullName }
    return (Join-Path $DigiByteDir 'digibyte-qt.exe')
}

# SHA-256 DigiByte-Core published for this installer: GitHub's asset digest, else
# the release's SHA256SUMS. '' when neither is available.
function Get-DigiByteInstallerSha256($asset) {
    if ($asset.sha256) { return $asset.sha256 }
    try {
        $sumsUrl = ($asset.url -replace '/[^/]+$', '/SHA256SUMS')
        $sums = (Invoke-WebRequest -Uri $sumsUrl -UseBasicParsing -TimeoutSec 20 -ErrorAction Stop).Content
        if ($sums -is [byte[]]) { $sums = [Text.Encoding]::ASCII.GetString($sums) }
        foreach ($line in ($sums -split "`n")) {
            if ($line -match ('^([0-9a-fA-F]{64})\s+\*?' + [regex]::Escape($asset.name) + '\s*$')) { return $Matches[1].ToLower() }
        }
    } catch {}
    return ''
}

# Windows Defender exclusions for the DigiByte installer (see Install-DigiByteBinaries).
# True when this call added the exclusion. Quiet no-op without Defender; a refusal
# (Tamper Protection, a company policy) is a warning, not a failure.
function Add-DefenderExclusion($path) {
    if (-not (Get-Command Add-MpPreference -ErrorAction SilentlyContinue)) { return $false }
    try {
        Ensure-Dir $path
        $existing = @((Get-MpPreference -ErrorAction Stop).ExclusionPath)
        if ($existing -contains $path) { return $false }   # already there: not ours to remove
        Add-MpPreference -ExclusionPath $path -ErrorAction Stop
        Log "  Windows Defender: excluded $path (DigiByte false positive)."
        return $true
    } catch {
        Log "  (could not add a Windows Defender exclusion for $path : $($_.Exception.Message))" 'WARN'
        return $false
    }
}
function Remove-DefenderExclusion($path) {
    try { Remove-MpPreference -ExclusionPath $path -ErrorAction Stop } catch {}
}

# Turn an antivirus block into instructions instead of a bare "contains a virus".
function Get-AvBlockMessage($msg) {
    if (Test-AppControlBlock $msg) {
        return "Windows Smart App Control blocked the DigiByte installer ($msg). DigiByte Core is not code-signed, so Smart App Control will not let it run. Turn it off in Windows Security > App & browser control > Smart App Control settings, then run the same one-liner again."
    }
    if ($msg -match 'virus|potentially unwanted') {
        return "antivirus blocked the DigiByte installer ($msg). This is a known false positive for the official DigiByte Core release. In Windows Security > Virus & threat protection > Protection history, choose Allow for the DigiByte item (or allow it in your antivirus), then run the same one-liner again."
    }
    return $msg
}

# Windows 11 Smart App Control blocks every program that is not code-signed with an
# established reputation ("An Application Control policy has blocked this file").
# DigiByte Core is not code-signed, so with it on DigiByte can neither install nor
# run, whatever Defender allows. Turning it off is what Windows Security > App &
# browser control > Smart App Control > Off does: the CI policy state to 0, then a
# policy refresh. Asked (or -Force), never from a non-interactive run: on most
# Windows 11 builds it cannot be turned back on without reinstalling Windows.
function Get-SmartAppControlState {
    try { return [int](Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy' -Name VerifiedAndReputablePolicyState -ErrorAction Stop).VerifiedAndReputablePolicyState } catch { return 0 }
}
function Test-AppControlBlock($msg) { return ("$msg" -match 'Application Control policy|Smart App Control') }
# True once Smart App Control is off (or was never on).
function Disable-SmartAppControl {
    if ((Get-SmartAppControlState) -eq 0) { return $true }
    Log '  Windows Smart App Control is on. It blocks DigiByte Core, which is not code-signed.' 'WARN'
    Log '  It is separate from Defender antivirus, so allowing DigiByte there does not help.' 'WARN'
    Log '  It can be turned off now. On most Windows 11 versions it cannot be turned back on without reinstalling Windows.' 'WARN'
    if (-not [Environment]::UserInteractive) { return $false }
    if (-not (Confirm-Step '   Turn Smart App Control off and continue?' $true)) { return $false }
    try {
        Set-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy' -Name VerifiedAndReputablePolicyState -Value 0 -Type DWord -ErrorAction Stop
    } catch {
        Log "  (could not turn Smart App Control off: $($_.Exception.Message))" 'WARN'
        return $false
    }
    $ciTool = Join-Path $env:SystemRoot 'System32\CiTool.exe'
    if (Test-Path $ciTool) {
        try {
            $p = Start-Process -FilePath $ciTool -ArgumentList @('--refresh', '--json') -WindowStyle Hidden -PassThru -ErrorAction Stop
            if (-not $p.WaitForExit(60000)) { try { $p.Kill() } catch {} }
        } catch {}
    }
    Log '  Smart App Control turned off.' 'OK'
    return $true
}

# DigiByte's own installer makes Start-menu and desktop shortcuts with no arguments,
# so DigiByte-Qt opened from one used the stock %APPDATA%\DigiByte - an empty folder -
# and offered to download the whole blockchain. Point every DigiByte-Qt shortcut that
# targets OUR install at our data dir and conf (all users, so it also works from the
# SYSTEM maintenance task), and make sure there is one on the desktop. Re-run after
# every DigiByte install/upgrade, because the installer recreates its shortcuts.
# Shortcuts for -testnet/-regtest/-signet, or to another DigiByte install, are left
# alone. Never fatal.
function Set-DigiByteShortcuts {
    try {
        $qt = Get-DigiByteQt
        if (-not (Test-Path $qt)) { return }
        $want  = Get-DgbQtArgs
        $shell = New-Object -ComObject WScript.Shell
        $roots = @("$env:ProgramData\Microsoft\Windows\Start Menu\Programs", "$env:PUBLIC\Desktop")
        foreach ($p in (Get-ChildItem (Split-Path -Parent $env:PUBLIC) -Directory -ErrorAction SilentlyContinue)) {
            $roots += (Join-Path $p.FullName 'Desktop')
            $roots += (Join-Path $p.FullName 'AppData\Roaming\Microsoft\Windows\Start Menu\Programs')
        }
        $fixed = 0; $onDesktop = $false
        foreach ($root in ($roots | Where-Object { Test-Path $_ })) {
            foreach ($f in (Get-ChildItem $root -Filter '*.lnk' -Recurse -ErrorAction SilentlyContinue)) {
                try {
                    $lnk = $shell.CreateShortcut($f.FullName)
                    if ($lnk.TargetPath -notlike "$DigiByteDir\*" -or (Split-Path -Leaf $lnk.TargetPath) -ne 'digibyte-qt.exe') { continue }
                    if ($lnk.Arguments -match '-(testnet|regtest|signet)') { continue }
                    if ($f.FullName -like '*\Desktop\*') { $onDesktop = $true }
                    if ($lnk.Arguments -eq $want -and $lnk.WorkingDirectory -eq $DigiByteDir) { continue }
                    $lnk.Arguments = $want
                    $lnk.WorkingDirectory = $DigiByteDir
                    $lnk.Save()
                    $fixed++
                } catch { Log "  (could not update shortcut $($f.FullName): $($_.Exception.Message))" 'WARN' }
            }
        }
        if (-not $onDesktop) {
            $lnk = $shell.CreateShortcut((Join-Path "$env:PUBLIC\Desktop" 'DigiByte Core.lnk'))
            $lnk.TargetPath = $qt
            $lnk.Arguments = $want
            $lnk.WorkingDirectory = $DigiByteDir
            $lnk.IconLocation = "$qt,0"
            $lnk.Save()
            $fixed++
        }
        if ($fixed) { Log "  DigiByte-Qt shortcuts now open $want ($fixed updated)." 'OK' }
    } catch {
        Log "  (could not update the DigiByte shortcuts: $($_.Exception.Message))" 'WARN'
    }
}

# Download the DigiByte win64 setup.exe and install it silently into $DigiByteDir.
function Install-DigiByteBinaries($asset) {
    # Windows Defender can flag the official DigiByte installer as "potentially
    # unwanted software" (a common false positive for crypto wallets) and delete it
    # the moment it is written, so the install died with "the file contains a
    # virus". So: when DigiByte publishes the installer's SHA-256, its download
    # folder is excluded from Defender, the hash is checked BEFORE anything runs
    # (a mismatch aborts and drops the exclusion), and only then is the DigiByte
    # install folder excluded too (Defender can also flag the installed wallet).
    # With no published hash nothing is excluded.
    $dlDir = Join-Path $Tmp 'digibyte-installer'
    $inst  = Join-Path $dlDir $asset.name
    $wantHash = Get-DigiByteInstallerSha256 $asset
    $excluded = $false
    if ($wantHash) { $excluded = Add-DefenderExclusion $dlDir }
    try {
        if (Test-Path $inst) { Remove-Item $inst -Force -ErrorAction SilentlyContinue }
        if (-not (Get-File $asset.url $inst)) {
            $hint = ''; if (-not $excluded) { $hint = ' (if antivirus removed it: allow the DigiByte installer, or install it by hand from https://github.com/DigiByte-Core/digibyte/releases)' }
            throw "could not download DigiByte from $($asset.url)$hint"
        }
        if ($wantHash) {
            $gotHash = ''
            try { $gotHash = (Get-FileHash $inst -Algorithm SHA256 -ErrorAction Stop).Hash.ToLower() } catch { throw (Get-AvBlockMessage $_.Exception.Message) }
            if ($wantHash -ne $gotHash) {
                Remove-Item $inst -Force -ErrorAction SilentlyContinue
                throw "DigiByte checksum mismatch (expected $wantHash, got $gotHash) - aborting, nothing was installed."
            }
            Log '  DigiByte installer checksum verified (SHA-256 published by DigiByte-Core).' 'OK'
            [void](Add-DefenderExclusion $DigiByteDir)
        } else {
            Log '  (no published DigiByte checksum; downloaded over HTTPS from GitHub)'
        }

        # NSIS silent install. /D=<dir> MUST be the last arg and cannot be quoted, so
        # the install dir must have no spaces (enforced up in the main flow).
        Log "  installing DigiByte $($asset.ver) silently to $DigiByteDir (this can take a minute)..."
        try { $proc = Start-Process -FilePath $inst -ArgumentList @('/S', "/D=$DigiByteDir") -Wait -PassThru -ErrorAction Stop }
        catch {
            $msg = $_.Exception.Message
            if (-not (Test-AppControlBlock $msg) -or -not (Disable-SmartAppControl)) { throw (Get-AvBlockMessage $msg) }
            try { $proc = Start-Process -FilePath $inst -ArgumentList @('/S', "/D=$DigiByteDir") -Wait -PassThru -ErrorAction Stop }
            catch {
                if (Test-AppControlBlock $_.Exception.Message) { throw 'Smart App Control is now off, but Windows applies that only after a restart. Restart the PC and run the same one-liner again - it skips what is already done.' }
                throw (Get-AvBlockMessage $_.Exception.Message)
            }
        }
        if ($proc -and $proc.ExitCode -ne 0) {
            throw "DigiByte installer exited with code $($proc.ExitCode) - the install may be incomplete (locked files?)."
        }
    } finally {
        Remove-Item $inst -Force -ErrorAction SilentlyContinue
        if ($excluded) { Remove-DefenderExclusion $dlDir }
    }
    Start-Sleep -Seconds 3
    $found = Get-ChildItem $DigiByteDir -Recurse -Filter 'digibyted.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $found) { throw "DigiByte installed but digibyted.exe was not found under $DigiByteDir." }
    Log "  + DigiByte $($asset.ver) -> $($found.FullName)" 'OK'
    Set-DigiByteShortcuts
}

# ---------------------------------------------------------------------------
#  digibyte.conf
# ---------------------------------------------------------------------------
# Writes a complete conf on a fresh box; on a re-run it TOPS UP an existing conf
# with any missing setting instead of overwriting it, so a user's edits and the
# existing RPC password survive.
function Write-DigiByteConf {
    Ensure-Dir $DataDir
    Ensure-Dir $DigiByteDir
    $cfg = Read-Conf $DgbConf
    $rpcUser = $cfg['rpcuser']; $rpcPass = $cfg['rpcpassword']

    # RAM-adaptive dbcache: 25% of physical RAM, capped at 8192 MB, floor 512 -
    # so it never OOMs a small box but still syncs fast on a big one.
    $ramMB = 4096; try { $ramMB = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB) } catch {}
    $dbcache = [Math]::Max(512, [Math]::Min(8192, [int]($ramMB * 0.25)))

    # Base settings every node needs. upnp/natpmp try to auto-forward P2P 12024.
    $required = [ordered]@{
        server='1'; listen='1'; discover='1'; dnsseed='1'; port='12024'; deprecatedrpc='addresses'
        upnp='1'; natpmp='1'
        prune='0'; txindex='1'
        blocksonly='0'; persistmempool='1'; maxmempool='1024'; mempoolexpiry='336'; datacarrier='1'
        maxconnections='32'; maxuploadtarget='5000'; dbcache="$dbcache"; par='0'; disablewallet='0'
        digidollar='1'
        rpcport="$RpcPort"; rpcbind='127.0.0.1'; rpcallowip='127.0.0.1'; rpcthreads='16'; rpcworkqueue='128'
        rest='0'; logtimestamps='1'; logips='0'; shrinkdebugfile='1'
    }
    # OPTIONAL service indexes - FULL node only. The snapshot already ships them
    # built, so on a seeded node these cost nothing extra and let this box serve
    # light clients + explorers. -Lean omits them to save disk + CPU.
    if (-not $script:LeanNode) {
        $required['coinstatsindex']       = '1'
        $required['blockfilterindex']     = 'basic'
        $required['peerblockfilters']     = '1'
        $required['peerbloomfilters']     = '1'
        $required['digidollarstatsindex'] = '1'
    }
    $addnodes = @('64.182.71.55:12024','64.182.71.56:12024')

    if (-not $rpcUser -or -not $rpcPass) {
        $rpcUser = 'digibyte'; $rpcPass = New-Password 32
        $svcBlock = ''
        if (-not $script:LeanNode) {
            $svcBlock = @"

# --- Extra service indexes (FULL node) ---------------------------------------
# Serve light clients + explorers. The snapshot ships these already built, so on
# a seeded node they cost nothing. A -Lean node omits them to save disk + CPU.
coinstatsindex=1
blockfilterindex=basic
peerblockfilters=1
peerbloomfilters=1
digidollarstatsindex=1
"@
        }
        $levelLabel = if ($script:LeanNode) { 'Lean' } else { 'Full Public Service' }
        $conf = @"
###############################################################################
# DigiByte Core $levelLabel Node Configuration  (written by install-digibyte.ps1)
#   - Helps the network: inbound peers, tx relay, full historical blocks + indexes
#   - upnp/natpmp try to auto-forward P2P 12024 on your router.
#   - Do NOT expose RPC $RpcPort to the public internet.
# Target: DigiByte Core v9.26.x mainnet
###############################################################################

# --- Node mode ---------------------------------------------------------------
server=1
listen=1
discover=1
dnsseed=1
port=12024
# Address data in RPC output - needed by explorers and DigiAsset-style clients.
deprecatedrpc=addresses
# Try to auto-open the P2P port on the router (UPnP / NAT-PMP).
upnp=1
natpmp=1

# --- Full archival node ------------------------------------------------------
# txindex MUST stay on to match the snapshot - turning it off later forces a
# full reindex, which throws away everything the seed just saved you.
prune=0
txindex=1

# --- Transaction relay / mempool ---------------------------------------------
blocksonly=0
persistmempool=1
maxmempool=1024
mempoolexpiry=336
datacarrier=1

# --- Peers / bandwidth -------------------------------------------------------
# DigiByte always makes its own 10 outbound connections, so 32 costs this node nothing
# in how well it follows the chain; the rest are slots for others to connect in. Light
# on old PCs and home routers (400 filled some routers' connection tables).
maxconnections=32
# MB a day of OLD blocks served to peers syncing from scratch - one of those can saturate
# a home upload link for hours. New blocks and transactions are always relayed.
maxuploadtarget=5000

# --- Performance -------------------------------------------------------------
# dbcache auto-sized to 25% of RAM (capped 8192 MB). par=0 auto-detects cores.
dbcache=$dbcache
par=0

# --- Wallet ------------------------------------------------------------------
# Wallet ENABLED. Set to 1 only if this box will never hold or receive coins.
disablewallet=0

# --- DigiDollar --------------------------------------------------------------
digidollar=1
$svcBlock
# --- RPC (LOCAL ONLY - never port-forward $RpcPort) ---------------------------
rpcport=$RpcPort
rpcbind=127.0.0.1
rpcallowip=127.0.0.1
rpcuser=$rpcUser
rpcpassword=$rpcPass
rpcthreads=16
rpcworkqueue=128

# --- REST / logging ----------------------------------------------------------
rest=0
logtimestamps=1
logips=0
shrinkdebugfile=1

# --- Seed peers (DNS discovery usually suffices) -----------------------------
addnode=64.182.71.55:12024
addnode=64.182.71.56:12024
"@
        Set-Content -Path $DgbConf -Value $conf -Encoding ASCII
        Log "  wrote digibyte.conf ($levelLabel node; dbcache=${dbcache}MB) + RPC credentials." 'OK'
    } else {
        # Existing conf: top up any required setting / addnode it is missing. It keeps
        # its node type: the optional service indexes are only topped up on a conf that
        # already has some, since adding them to a synced lean node means hours of
        # index building at its next start.
        $raw = (Get-Content $DgbConf -Raw); $added = @()
        $optional = 'coinstatsindex', 'blockfilterindex', 'peerblockfilters', 'peerbloomfilters', 'digidollarstatsindex'
        $hasOptional = @($optional | Where-Object { $cfg.ContainsKey($_) }).Count -gt 0
        $lines = @()
        foreach ($k in $required.Keys) {
            if (($optional -contains $k) -and -not $hasOptional) { continue }
            if (-not $cfg.ContainsKey($k)) { $lines += ("$k=" + $required[$k]); $added += $k }
        }
        foreach ($ip in $addnodes) {
            if ($raw -notmatch [regex]::Escape("addnode=$ip")) { $lines += "addnode=$ip"; $added += "addnode=$ip" }
        }
        if ($lines.Count) {
            # On its own line, even when the file doesn't end with a newline.
            $pre = if ($raw -and -not $raw.EndsWith("`n")) { "`r`n" } else { '' }
            [IO.File]::AppendAllText($DgbConf, $pre + (($lines -join "`r`n") + "`r`n"), [Text.Encoding]::ASCII)
        }
        if ($added.Count -gt 0) { Log ("  topped up digibyte.conf (added: {0})" -f ($added -join ', ')) }
        else { Log '  digibyte.conf already complete - leaving it.' }
    }
    return @{ user = $rpcUser; pass = (Read-Conf $DgbConf)['rpcpassword'] }
}

# ---------------------------------------------------------------------------
#  Snapshot seeding
# ---------------------------------------------------------------------------
# Download with a BITS job: live %/speed/ETA, auto-resumes dropped connections
# (and resumes an in-progress job if the script is re-run). Falls back to a
# plain download if BITS is unavailable. Returns $true on success.
function Get-DownloadWithProgress($url, $dest, $label) {
    Import-Module BitsTransfer -ErrorAction SilentlyContinue
    if (Get-Command Start-BitsTransfer -ErrorAction SilentlyContinue) {
        $name = 'DigiByteSeed'
        try {
            $job = Get-BitsTransfer -Name $name -ErrorAction SilentlyContinue | Where-Object { $_.FileList.RemoteName -eq $url } | Select-Object -First 1
            if (-not $job) {
                Get-BitsTransfer -Name $name -ErrorAction SilentlyContinue | Remove-BitsTransfer -ErrorAction SilentlyContinue
                $job = Start-BitsTransfer -Source $url -Destination $dest -DisplayName $name -Asynchronous -Priority Foreground -ErrorAction Stop
            } else { Log '  resuming an in-progress download...' }
            # A job an earlier run left stopped (error, or suspended) gets one more try
            # rather than being thrown away with everything it already downloaded.
            if ($job.JobState -in 'Error','Suspended') { try { Resume-BitsTransfer -BitsJob $job -Asynchronous -ErrorAction SilentlyContinue | Out-Null } catch {}; Start-Sleep -Seconds 2 }
            $lastBytes = 0; $lastTime = Get-Date; $lastLogPct = -10
            while ($job.JobState -in 'Connecting','Transferring','Queued','TransientError') {
                if ($job.JobState -eq 'TransientError') { try { $job | Resume-BitsTransfer -Asynchronous -ErrorAction SilentlyContinue | Out-Null } catch {} }
                $bt = $job.BytesTransferred; $tot = $job.BytesTotal; $now = Get-Date
                $secs = ($now - $lastTime).TotalSeconds
                $spd = if ($secs -ge 1) { ($bt - $lastBytes) / $secs } else { $null }
                if ($spd -ne $null) { $lastBytes = $bt; $lastTime = $now }
                if ($tot -gt 0 -and $tot -lt [uint64]::MaxValue) {   # MaxValue = size not known yet
                    $pct = [int](($bt / $tot) * 100)
                    $eta = if ($spd -and $spd -gt 0) { [TimeSpan]::FromSeconds([int](($tot - $bt) / $spd)).ToString() } else { '--:--:--' }
                    Write-Progress -Activity "Downloading $label snapshot" -PercentComplete $pct `
                        -Status ("{0:N1} / {1:N1} GB   {2}%   {3:N1} MB/s   ETA {4}" -f ($bt/1GB),($tot/1GB),$pct,(($(if($spd){$spd}else{0}))/1MB),$eta)
                    if ($pct -ge $lastLogPct + 10) { Log ("  ...download {0}% ({1:N1}/{2:N1} GB)" -f $pct,($bt/1GB),($tot/1GB)); $lastLogPct = $pct }
                }
                Update-SupervisorPause
                Stop-DigiByteDuringSeed
                Start-Sleep -Seconds 2
            }
            Write-Progress -Activity "Downloading $label snapshot" -Completed
            if ($job.JobState -eq 'Transferred') { Complete-BitsTransfer -BitsJob $job; return $true }
            Log "  download ended in state '$($job.JobState)'." 'WARN'; $job | Remove-BitsTransfer -ErrorAction SilentlyContinue; return $false
        } catch { Log "  (BITS unavailable: $($_.Exception.Message)) - falling back." 'WARN' }
    }
    try { Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing -TimeoutSec 0; return (Test-Path $dest) } catch { return $false }
}

# Extract with a "still working" heartbeat, since tar shows nothing for minutes
# on a huge archive and the heavy disk I/O can look like a freeze.
function Expand-WithProgress($archive, $destDir, $label) {
    # DriveInfo.AvailableFreeSpace does a live syscall every read; Get-PSDrive's
    # .Free is cached and jitters (would show negative deltas mid-extract).
    $drive = (Split-Path $destDir -Qualifier).TrimEnd(':')
    $di = try { New-Object System.IO.DriveInfo $drive } catch { $null }
    $freeBefore = if ($di) { $di.AvailableFreeSpace } else { 0 }
    Log "  extracting $label - heavy disk activity for several minutes; this is NORMAL, not frozen." 'WARN'
    # Unpack beside the destination and move into place only on success: extracting
    # straight in left a half-written blocks\ after a failure, and a re-run then skipped
    # seeding ("existing blockchain left alone") and started DigiByte on a damaged chain.
    $stage = Join-Path (Split-Path $destDir -Parent) ((Split-Path $destDir -Leaf) + '.extracting')
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue }
    Ensure-Dir $stage
    # Windows' own tar (not Git's GNU tar from PATH), one argument string with quoted
    # paths - an array -ArgumentList splits a path containing a space under PS 5.1.
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    $p = Start-Process -FilePath $tar -ArgumentList "-xzf `"$archive`" -C `"$stage`"" -PassThru -WindowStyle Hidden
    $t0 = Get-Date
    while (-not $p.HasExited) {
        Start-Sleep -Seconds 5
        Update-SupervisorPause
        Stop-DigiByteDuringSeed
        $written = 0; if ($di) { try { $written = [math]::Max(0, $freeBefore - $di.AvailableFreeSpace) } catch {} }
        Write-Progress -Activity "Extracting $label snapshot" -Status ("~{0:N1} GB written   elapsed {1}   (working, please wait...)" -f ($written/1GB), (((Get-Date)-$t0).ToString('hh\:mm\:ss')))
    }
    Write-Progress -Activity "Extracting $label snapshot" -Completed
    if ($p.ExitCode -ne 0) { Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue; return $false }
    # Once more right before the swap: a DigiByte started during the extract would
    # have recreated blocks\ under us.
    Stop-DigiByteDuringSeed -Now
    if (-not (Clear-SeedTarget $destDir)) { Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue; return $false }
    try {
        Ensure-Dir $destDir
        foreach ($item in @(Get-ChildItem -LiteralPath $stage -Force)) {
            Move-Item -LiteralPath $item.FullName -Destination (Join-Path $destDir $item.Name) -Force
        }
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
        return $true
    } catch {
        Log "  could not move the extracted $label into place: $($_.Exception.Message)" 'WARN'
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
        return $false
    }
}

function Get-Snapshot($url, $sha, $destDir, $label) {
    $dlFile = Join-Path $Tmp (Split-Path $url -Leaf)
    $h = ''
    # A finished download from a run that stopped during the check or the unpack:
    # reuse it when it is the right file instead of fetching it all again.
    if (Test-Path $dlFile) {
        Log "  found the $label snapshot downloaded by an earlier run - checking it (a few minutes)..."
        try { $h = (Get-FileHash $dlFile -Algorithm SHA256).Hash.ToLower() } catch {}
        if ($h -ne ("$sha").ToLower()) { $h = ''; Remove-Item $dlFile -Force -ErrorAction SilentlyContinue }
        else { Log '  it is complete and correct - no need to download it again.' 'OK' }
    }
    if (-not $h) {
        Log "  downloading $label snapshot (large; resumable - safe to leave running)..." 'STEP'
        if (-not (Get-DownloadWithProgress $url $dlFile $label) -or -not (Test-Path $dlFile)) { Log "  $label download failed - will sync normally." 'WARN'; return $false }
        Log "  verifying $label checksum (reads the whole file, a few minutes)..."
        $h = (Get-FileHash $dlFile -Algorithm SHA256).Hash.ToLower()
    }
    if ($h -ne ("$sha").ToLower()) { Remove-Item $dlFile -Force -ErrorAction SilentlyContinue; Log "  $label checksum MISMATCH - discarding (will sync normally)." 'WARN'; return $false }
    Log '  checksum OK.' 'OK'
    Stop-DigiByteDuringSeed -Now
    if (-not (Clear-SeedTarget $destDir)) { Remove-Item $dlFile -Force -ErrorAction SilentlyContinue; return $false }
    Ensure-Dir $destDir
    $ok = Expand-WithProgress $dlFile $destDir $label
    Remove-Item $dlFile -Force -ErrorAction SilentlyContinue
    if (-not $ok) { Log "  $label snapshot extract failed - will sync normally." 'WARN'; return $false }
    return $true
}

# Supervisor pause (see $SupervisorPause). Only when a DigiAsset node is installed;
# only our own pause is removed again.
function Set-SupervisorPause {
    if (-not (Test-Path (Split-Path $SupervisorPause))) { return $false }
    if (Test-Path $SupervisorPause) { return $false }   # someone else's pause: leave it
    try { Set-Content -Path $SupervisorPause -Value "$(Get-Date -Format s) install-digibyte: seeding from the snapshot" -Encoding ASCII; return $true } catch { return $false }
}
$script:OwnSupervisorPause = $false
function Update-SupervisorPause {
    if ($script:OwnSupervisorPause -and (Test-Path $SupervisorPause)) { try { (Get-Item $SupervisorPause).LastWriteTime = Get-Date } catch {} }
}

# Seeding guard. Nothing may run DigiByte on the data folder being seeded, yet
# something on the PC can start it during the hours the download and extract take -
# above all the supervisor of an earlier DigiAsset node install (DigiStampNode task),
# which relaunches DigiByte every minute and can't be paused once its folder is gone
# while it keeps running. So while seeding, a DigiByte on this data folder is closed
# as soon as it appears, and the log names what started it. When that was the node
# supervisor, the supervisor is stopped too; it comes back at the next logon. A
# DigiByte running on a different -datadir is left alone. Checked every 10 seconds.
# DigiByte processes running on the data folder being seeded. Which folder: -datadir=
# when given; otherwise DigiByte-Qt's saved choice (strDataDir), else the stock
# %APPDATA%\DigiByte.
function Get-SeedTargetDigiByte {
    $ours = @()
    foreach ($p in @(Get-CimInstance Win32_Process -Filter "Name='digibyte-qt.exe' OR Name='digibyted.exe'" -ErrorAction SilentlyContinue)) {
        $cl = "$($p.CommandLine)"
        $dir = ''
        if ($cl -match '-datadir=("([^"]+)"|(\S+))') { $dir = if ($Matches[2]) { $Matches[2] } else { $Matches[3] } }
        elseif ($p.Name -eq 'digibyte-qt.exe') { try { $dir = (Get-ItemProperty 'HKCU:\Software\DigiByte\DigiByte-Qt' -Name strDataDir -ErrorAction Stop).strDataDir } catch {} }
        if (-not $dir) { $dir = Join-Path $env:APPDATA 'DigiByte' }
        if ($dir.TrimEnd('\') -ieq $DgbData.TrimEnd('\')) { $ours += $p }
    }
    return $ours
}
$script:SeedGuardNext = [datetime]::MinValue
function Stop-DigiByteDuringSeed([switch]$Now) {
    if (-not $Now -and (Get-Date) -lt $script:SeedGuardNext) { return }
    $script:SeedGuardNext = (Get-Date).AddSeconds(10)
    $ours = @(Get-SeedTargetDigiByte)
    if (-not $ours.Count) { return }
    foreach ($p in $ours) {
        $parent = Get-CimInstance Win32_Process -Filter "ProcessId=$($p.ParentProcessId)" -ErrorAction SilentlyContinue
        $by = if ($parent) { "$($parent.Name) (PID $($parent.ProcessId)) $($parent.CommandLine)" } else { "PID $($p.ParentProcessId), no longer running" }
        Log "  DigiByte is running on the folder being seeded - closing it until the snapshot is in place. Started by: $by" 'WARN'
        if ($parent -and "$($parent.CommandLine)" -match '-Mode\s+LaunchNode') {
            Log '  that is the DigiAsset node supervisor (DigiStampNode task): stopping it too. It starts again at the next logon.' 'WARN'
            Stop-Process -Id $parent.ProcessId -Force -ErrorAction SilentlyContinue
        }
    }
    try { Invoke-DgbRpc 'stop' | Out-Null } catch {}
    foreach ($p in $ours) { try { (Get-Process -Id $p.ProcessId -ErrorAction Stop).CloseMainWindow() | Out-Null } catch {} }
    $ids = @($ours | ForEach-Object { $_.ProcessId })
    for ($w = 0; $w -lt 60 -and @(Get-Process -Id $ids -ErrorAction SilentlyContinue).Count; $w++) { Start-Sleep -Seconds 1 }
    Get-Process -Id $ids -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
}

# Last check before unpacking. Restore-Snapshot only seeds a data folder that had no
# blocks\, but the download takes hours, and meanwhile DigiByte can be started
# anyway: by hand, at logon, or by a DigiAsset node's supervisor. It then began a
# sync from genesis, and the snapshot landed on a running DigiByte. So stop it, and
# drop the blocks\ + chainstate\ it began meanwhile; the snapshot replaces them.
# wallets\ is never touched. False = don't unpack.
# A blockchain worth keeping? A few GB of blocks\ is a sync from scratch that only
# just began - DigiByte started before seeding, or after a seed that failed - and it
# blocked every later seed. The snapshot is far quicker. Returns its size in GB, or
# $null when there is no chain, a real one, or a pruned one.
function Get-PartialChainGB {
    $b = Join-Path $DgbData 'blocks'
    if (-not (Test-Path $b)) { return $null }
    $prune = "$((Read-Conf $DgbConf)['prune'])"
    if ($prune -and $prune -ne '0') { return $null }
    $sz = [double](Get-ChildItem $b -Recurse -File -Force -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum
    if ($sz -lt 5GB) { return [math]::Round($sz / 1GB, 1) }
    return $null
}

function Clear-SeedTarget($destDir) {
    Stop-DigiByteDuringSeed -Now
    if (@(Get-SeedTargetDigiByte).Count) {
        Log '  DigiByte is still running on this data folder - not unpacking the snapshot under it.' 'WARN'
        return $false
    }
    foreach ($d in 'blocks', 'chainstate', 'indexes') {
        $p = Join-Path $destDir $d
        if (-not (Test-Path $p)) { continue }
        Log "  removing the partial $d\ (the snapshot replaces it; wallets are kept)."
        try { Remove-Item $p -Recurse -Force -ErrorAction Stop }
        catch { Log "  could not remove $p ($($_.Exception.Message)) - syncing normally." 'WARN'; return $false }
    }
    return $true
}

# Restore the blockchain from the snapshot manifest so the wallet skips the
# multi-day sync. Only runs when there's no blocks\ already; any failure
# (unreachable / checksum / extract) falls back to a normal sync. Returns the
# snapshot height on success, or $null. A DigiAsset node's supervisor is paused
# for the whole step, so it can't start DigiByte while the snapshot downloads.
function Restore-Snapshot {
    $script:OwnSupervisorPause = Set-SupervisorPause
    try { return (Restore-SnapshotCore) }
    finally {
        if ($script:OwnSupervisorPause) { Remove-Item $SupervisorPause -Force -ErrorAction SilentlyContinue }
        $script:OwnSupervisorPause = $false
    }
}
function Restore-SnapshotCore {
    if (-not $SnapshotUrl) { return $null }
    if (Test-Path (Join-Path $DataDir 'blocks')) {
        $partial = Get-PartialChainGB
        if ($null -eq $partial) { Log '  a blockchain is already in the data folder - nothing to seed.' 'OK'; return $null }
        Log "  found only a partial blockchain ($partial GB - a sync from scratch that had just begun)." 'WARN'
        if (-not (Confirm-Step '  Replace it with the snapshot? Much faster; your wallet is kept.' $true)) {
            Log '  keeping it - DigiByte carries on syncing from where it is.'
            return $null
        }
    }
    if (-not (Test-Path (Join-Path $env:SystemRoot 'System32\tar.exe'))) {
        Log '  seeding needs tar.exe (Windows 10 1803+); syncing normally.' 'WARN'; return $null
    }
    Log 'Fetching snapshot manifest...' 'STEP'
    # Parse defensively: R2/other hosts may serve .json as octet-stream, in which
    # case Invoke-RestMethod would hand back raw text instead of an object. Fetch
    # the text, strip any UTF-8 BOM, and ConvertFrom-Json ourselves.
    $m = $null
    try {
        $resp = Invoke-WebRequest -Uri $SnapshotUrl -UseBasicParsing -TimeoutSec 30
        $txt = $resp.Content
        if ($txt -is [byte[]]) { $txt = [System.Text.Encoding]::UTF8.GetString($txt) }
        $txt = $txt.TrimStart([char]0xFEFF, [char]0xEF, [char]0xBB, [char]0xBF)
        $m = $txt | ConvertFrom-Json
    } catch { Log '  snapshot manifest unreachable/invalid - syncing normally.' 'WARN'; return $null }
    if (-not $m -or -not $m.baseUrl) { Log '  snapshot manifest has no baseUrl - syncing normally.' 'WARN'; return $null }
    # Defensive: an older/corrupt manifest could carry digibyte as a STRING (a
    # stringified JSON blob, sometimes BOM-prefixed) instead of a nested object.
    if ($m.digibyte -is [string]) {
        try { $m.digibyte = (($m.digibyte).TrimStart([char]0xFEFF, [char]0xEF, [char]0xBB, [char]0xBF) | ConvertFrom-Json) } catch {}
    }
    if (-not $m.digibyte) { Log '  manifest has no DigiByte snapshot - syncing normally.' 'WARN'; return $null }

    $base  = ("$($m.baseUrl)").TrimEnd('/')
    $url   = "$base/$($m.digibyte.file)"
    $szGB  = if ($m.digibyte.sizeBytes) { [double]$m.digibyte.sizeBytes / 1GB } else { 0 }
    Log ("  snapshot: {0}   height {1:N0}   DigiByte {2}{3}" -f `
            $m.digibyte.file, [int]$m.digibyte.height, $m.digibyte.version, `
            $(if ($szGB) { "   ~{0:N1} GB download" -f $szGB } else { '' }))

    # Free-space sanity check. The archive is downloaded AND extracted on the same
    # drive, so peak usage is the compressed file plus everything it unpacks to -
    # block data barely compresses, so budget ~2.5x the download and leave room for
    # the chain to keep growing. Warn (and let the user bail) rather than filling
    # the disk mid-extract, which would leave a half-written data directory.
    if ($szGB -gt 0) {
        $need = $szGB * 2.5
        try {
            $drv  = (Split-Path $DataDir -Qualifier).TrimEnd(':')
            $free = (New-Object System.IO.DriveInfo $drv).AvailableFreeSpace / 1GB
            Log ("  disk: {0:N1} GB free on {1}:  (need roughly {2:N1} GB for download + extract)" -f $free, $drv, $need)
            if ($free -lt $need) {
                Log ("  LOW DISK SPACE - {0:N1} GB free, ~{1:N1} GB recommended." -f $free, $need) 'WARN'
                if (-not (Confirm-Step '  Continue seeding anyway?' $false)) {
                    Log '  seeding skipped by user - will sync normally.' 'WARN'; return $null
                }
            }
        } catch { Log '  (could not check free disk space)' 'WARN' }
    }

    Ensure-Dir $DataDir
    if (Get-Snapshot $url $m.digibyte.sha256 $DataDir 'DigiByte blockchain') {
        Log "  + blockchain seeded (height $([int]$m.digibyte.height))." 'OK'
        return [int]$m.digibyte.height
    }
    return $null
}

# ---------------------------------------------------------------------------
#  Run / RPC / wallet
# ---------------------------------------------------------------------------
function Start-DigiByteWallet {
    if ($Headless) {
        $dgb = Get-Digibyted
        if (-not (Test-Path $dgb)) { return $false }
        Add-ProgramAllowRule 'DigiByte (digibyted)' $dgb
        if (-not (Test-ProcRunning 'digibyted')) {
            Start-Process $dgb -ArgumentList (Get-DgbQtArgs) -WindowStyle Hidden
        }
        return $true
    }
    $qt = Get-DigiByteQt
    if (-not (Test-Path $qt)) { return $false }
    Add-ProgramAllowRule 'DigiByte wallet (digibyte-qt)' $qt
    if (-not (Test-ProcRunning 'digibyte-qt')) {
        # Only one process may hold the datadir, so stop the daemon first if a
        # previous headless run left it running.
        # RPC stop first and wait (up to 5 min) - a hard kill can corrupt chainstate
        # and force a long rebuild; kill only as the last resort.
        if (Test-ProcRunning 'digibyted') {
            try { Invoke-DgbRpc 'stop' | Out-Null } catch {}
            for ($w = 0; $w -lt 300 -and (Test-ProcRunning 'digibyted'); $w++) { Start-Sleep -Seconds 1 }
            if (Test-ProcRunning 'digibyted') {
                Log '  DigiByte daemon did not exit within 5 min of RPC stop - forcing it.' 'WARN'
                Get-Process digibyted -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
                for ($w = 0; $w -lt 15 -and (Test-ProcRunning 'digibyted'); $w++) { Start-Sleep -Seconds 1 }
            }
        }
        Start-Process $qt -ArgumentList (Get-DgbQtArgs)   # paths validated space-free
    }
    return $true
}

# Register the logon auto-start. The guard means a manual launch isn't doubled.
function Register-LogonTask {
    $exe      = if ($Headless) { Get-Digibyted } else { Get-DigiByteQt }
    $procName = if ($Headless) { 'digibyted' } else { 'digibyte-qt' }
    $arguments = Get-DgbQtArgs   # arg must be space-free (no quotes)
    $guard = "if (-not (Get-Process '$procName' -ErrorAction SilentlyContinue)) { Start-Process -FilePath '$exe' -WorkingDirectory '$DigiByteDir' -ArgumentList '$arguments' }"
    $a = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-WindowStyle Hidden -ExecutionPolicy Bypass -Command `"$guard`""
    $t = New-ScheduledTaskTrigger -AtLogOn
    $u = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero)
    Register-ScheduledTask -TaskName $TaskWallet -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null
}

# Generic DigiByte RPC call - returns the parsed .result (throws on failure).
function Invoke-DgbRpc([string]$method, [string]$paramsJson = '[]') {
    $cfg = Read-Conf $DgbConf
    $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
    $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
    $body = '{"jsonrpc":"1.0","id":"setup","method":"' + $method + '","params":' + $paramsJson + '}'
    $r = Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType 'text/plain' `
            -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 20 -Body $body
    return $r.result
}

# Sync progress via RPC (0..1). $null when RPC isn't reachable OR answered without
# a real result - DigiByte can reply 200 with {"result":null,"error":...} while it
# is still starting, and [double]$null silently becomes 0, which would otherwise
# read as "RPC is up, 0% synced" and let the caller march on too early.
function Get-DigiByteProgress {
    try {
        $info = Invoke-DgbRpc 'getblockchaininfo'
        if ($null -eq $info -or $null -eq $info.verificationprogress) { return $null }
        return [double]$info.verificationprogress
    } catch { return $null }
}

# DigiByte RPC just needs to RESPOND - we do NOT wait for a full sync.
function Wait-ForDigiByteRpc([int]$timeoutSec = 300) {
    $tries = [Math]::Max(1, [int]($timeoutSec / 3))
    for ($i = 0; $i -lt $tries; $i++) {
        if ($null -ne (Get-DigiByteProgress)) { return $true }
        Start-Sleep -Seconds 3
    }
    return ($null -ne (Get-DigiByteProgress))
}

# Modern DigiByte Core (Bitcoin Core base) does NOT auto-create a wallet, so a
# fresh node has nothing to receive into. Idempotent.
function Ensure-DigiByteWallet {
    try { $loaded = @(Invoke-DgbRpc 'listwallets'); if ($loaded.Count -gt 0) { return } }
    catch { return }   # RPC not ready yet
    # None loaded: open the wallet already on this PC rather than making a second one -
    # ours, else a DigiAsset node's "digiasset", else the only one there is.
    # load_on_startup: DigiByte reopens only the wallets listed in its settings.json,
    # so without it the wallet was gone after the next restart.
    $onDisk = @()
    try { $onDisk = @((Invoke-DgbRpc 'listwalletdir').wallets | ForEach-Object { "$($_.name)" }) } catch {}
    $pick = $null
    foreach ($n in 'wallet', 'digiasset') { if ($onDisk -contains $n) { $pick = $n; break } }
    if ($null -eq $pick -and $onDisk.Count -eq 1) { $pick = $onDisk[0] }
    if ($null -ne $pick) {
        try {
            Invoke-DgbRpc 'loadwallet' ('{"filename":' + (ConvertTo-Json $pick) + ',"load_on_startup":true}') | Out-Null
            Log "  loaded the DigiByte wallet `"$pick`" already on this PC." 'OK'; return
        } catch { Log "  could not load the DigiByte wallet `"$pick`": $($_.Exception.Message)" 'WARN'; return }
    }
    if ($onDisk.Count -gt 1) { Log "  DigiByte has several wallets ($($onDisk -join ', ')) and none is loaded - open yours in DigiByte-Qt (File > Open Wallet)." 'WARN'; return }
    try {
        Invoke-DgbRpc 'createwallet' '{"wallet_name":"wallet","load_on_startup":true}' | Out-Null
        Log '  created a DigiByte wallet. ENCRYPT it + back up wallet.dat (see the notes at the end).' 'OK'
    } catch { Log "  could not create a wallet yet: $($_.Exception.Message)" 'WARN' }
}

# Offer to encrypt the wallet. Encrypting requires a passphrase to SPEND;
# receiving still works without one. The passphrase is never stored or logged.
function Protect-Wallet {
    if ($NoEncryptPrompt -or $Force -or -not [Environment]::UserInteractive) { return }
    Ensure-DigiByteWallet
    $wi = $null
    try { $wi = Invoke-DgbRpc 'getwalletinfo' } catch { return }   # no wallet/RPC yet
    if ($null -ne $wi -and $null -ne $wi.unlocked_until) { Log '  wallet is already encrypted - good.' 'OK'; return }

    Write-Host "`n--- Protect your wallet (recommended) ---" -ForegroundColor Cyan
    Write-Host 'Encrypting means a passphrase is needed to SPEND your coins, so someone with' -ForegroundColor White
    Write-Host 'access to this PC cannot drain it. Receiving still works normally.' -ForegroundColor White
    Write-Host 'WRITE THE PASSPHRASE DOWN and keep it safe - if you lose it, the coins are GONE.' -ForegroundColor Yellow
    Write-Host 'There is no reset or recovery.' -ForegroundColor Yellow
    if ((Read-Host 'Encrypt the wallet now? (Y/n)') -match '^[Nn]') {
        Log '  skipped wallet encryption. You can do it later in DigiByte-Qt: Settings > Encrypt Wallet.' 'WARN'
        return
    }
    for ($i = 0; $i -lt 3; $i++) {
        $sec1 = Read-Host 'Enter a wallet passphrase' -AsSecureString
        $sec2 = Read-Host 'Re-enter to confirm'       -AsSecureString
        $p1 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec1))
        $p2 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec2))
        if ($p1 -ne $p2)      { Write-Host '  Passphrases do not match - try again.' -ForegroundColor Yellow; continue }
        if ($p1.Length -lt 8) { Write-Host '  Please use at least 8 characters.'    -ForegroundColor Yellow; continue }
        try {
            # JSON-escape backslash first, then double-quote, so odd passphrases survive.
            $esc = ($p1 -replace '\\', '\\\\') -replace '"', '\"'
            Invoke-DgbRpc 'encryptwallet' ('["' + $esc + '"]') | Out-Null
            Log '  wallet ENCRYPTED. Write the passphrase down now if you have not already.' 'OK'
            $p1 = $null; $p2 = $null; $esc = $null
            # Older DigiByte Core shut down after encrypting; current versions carry on.
            Start-Sleep -Seconds 5
            $proc = if ($Headless) { 'digibyted' } else { 'digibyte-qt' }
            if (-not (Test-ProcRunning $proc)) {
                Start-DigiByteWallet | Out-Null
                Wait-ForDigiByteRpc 180 | Out-Null
            }
        } catch {
            Log "  encryptwallet failed: $($_.Exception.Message). Encrypt later in DigiByte-Qt (Settings > Encrypt Wallet)." 'WARN'
        }
        break
    }
}

# Same as Invoke-DgbRpc but aimed at a NAMED wallet (needed once several are open).
function Invoke-DgbWalletRpc([string]$wallet, [string]$method, [string]$paramsJson = '[]') {
    $cfg = Read-Conf $DgbConf
    $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
    $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
    $body = '{"jsonrpc":"1.0","id":"setup","method":"' + $method + '","params":' + $paramsJson + '}'
    $r = Invoke-RestMethod -Uri ("http://127.0.0.1:$port/wallet/" + [uri]::EscapeDataString($wallet)) -Method Post -ContentType 'text/plain' `
            -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 60 -Body $body
    return $r.result
}

# ---------------------------------------------------------------------------
#  Wallet setup: backup to Documents, USB copy, reopen at start-up, address
#  (the same steps as setup-digiasset.ps1)
# ---------------------------------------------------------------------------
function Get-WalletBackupDir {
    $docs = [Environment]::GetFolderPath('MyDocuments')
    if (-not $docs) { $docs = $DigiByteDir }
    return (Join-Path $docs 'DigiByte Wallet Backup')
}
# Every open wallet, copied with backupwallet: consistent while DigiByte runs, and an
# encrypted wallet's copy stays encrypted. Returns the files written.
function Backup-WalletToDocuments {
    $dir = Get-WalletBackupDir
    $wallets = @()
    try { $wallets = @(Invoke-DgbRpc 'listwallets') } catch { Log "  wallet backup skipped - DigiByte is not answering: $($_.Exception.Message)" 'WARN'; return @() }
    if ($wallets.Count -eq 0) { Log '  wallet backup skipped - no wallet is open in DigiByte.' 'WARN'; return @() }
    Ensure-Dir $dir
    $made = @()
    foreach ($w in $wallets) {
        $name = if ("$w") { "$w" } else { 'wallet' }
        $dest = Join-Path $dir ("{0}-{1:yyyy-MM-dd-HHmmss}.dat" -f ($name -replace '[^A-Za-z0-9_.-]', '_'), (Get-Date))
        try {
            Invoke-DgbWalletRpc "$w" 'backupwallet' ('[' + (ConvertTo-Json $dest) + ']') | Out-Null
            if (Test-Path $dest) { $made += $dest; Log "  wallet '$name' backed up -> $dest" 'OK' }
            else { Log "  wallet '$name' backup did not appear at $dest" 'WARN' }
        } catch { Log "  wallet '$name' backup FAILED: $($_.Exception.Message)" 'WARN' }
    }
    return $made
}
# DigiByte stopped: its wallet files are consistent, so a plain copy is a backup.
function Copy-WalletFilesToDocuments {
    $made = @()
    $dest = Join-Path (Get-WalletBackupDir) ("wallet-files-{0:yyyy-MM-dd-HHmmss}" -f (Get-Date))
    foreach ($src in @((Join-Path $DataDir 'wallets'), (Join-Path $DataDir 'wallet.dat'))) {
        if (-not (Test-Path $src)) { continue }
        try { Ensure-Dir $dest; Copy-Item $src $dest -Recurse -Force; $made += $dest; Log "  copied $src -> $dest" 'OK' }
        catch { Log "  could not copy $src : $($_.Exception.Message)" 'WARN' }
    }
    return @($made | Select-Object -Unique)
}
# A backup on the same disk does not survive the disk. Offer every removable drive.
function Copy-WalletBackupToUsb($files) {
    if (-not $files -or @($files).Count -eq 0) { return }
    $usb = @(Get-CimInstance Win32_LogicalDisk -Filter 'DriveType=2' -ErrorAction SilentlyContinue | Where-Object { $_.Size -gt 0 })
    if ($usb.Count -eq 0 -or $Force -or -not [Environment]::UserInteractive) {
        Log "  tip: copy $(Get-WalletBackupDir) to a USB stick too - a backup on this disk is lost with the disk."
        return
    }
    foreach ($d in $usb) {
        $label = if ($d.VolumeName) { "$($d.DeviceID) ($($d.VolumeName))" } else { $d.DeviceID }
        if (-not (Confirm-Step "  Copy the wallet backup to the USB drive $label as well?" $true)) { continue }
        try {
            $t = Join-Path "$($d.DeviceID)\" 'DigiByte Wallet Backup'
            Ensure-Dir $t
            foreach ($f in $files) { Copy-Item $f $t -Recurse -Force }
            Log "  wallet backup copied to $t" 'OK'
            return
        } catch { Log "  could not copy to $label : $($_.Exception.Message)" 'WARN' }
    }
}
# DigiByte reopens at start-up only the wallets listed in <datadir>\settings.json.
function Test-WalletAutoLoad([string]$name) {
    try { return (@((Get-Content (Join-Path $DataDir 'settings.json') -Raw | ConvertFrom-Json).wallet) -contains $name) } catch { return $false }
}
# Every open wallet in that list - unload + load, both with load_on_startup, puts a
# missing one there. $true when all are listed, $null when DigiByte is not answering.
function Confirm-WalletAutoLoad {
    $wallets = @()
    try { $wallets = @(Invoke-DgbRpc 'listwallets') } catch { return $null }
    if ($wallets.Count -eq 0) { return $false }
    $ok = $true
    foreach ($w in $wallets) {
        if (Test-WalletAutoLoad "$w") { continue }
        $j = ConvertTo-Json "$w"
        try {
            Invoke-DgbRpc 'unloadwallet' ('{"wallet_name":' + $j + ',"load_on_startup":true}') | Out-Null
            Invoke-DgbRpc 'loadwallet' ('{"filename":' + $j + ',"load_on_startup":true}') | Out-Null
        } catch { Log "  (could not re-open wallet '$w': $($_.Exception.Message))" 'WARN' }
        if (Test-WalletAutoLoad "$w") { Log "  wallet '$w' now opens whenever DigiByte starts." 'OK' }
        else { $ok = $false; Log "  wallet '$w' may not open after a restart - if it is missing, use File > Open Wallet in DigiByte-Qt." 'WARN' }
    }
    return $ok
}
# An address to receive DGB: the one labelled "receive" if this script made one
# before, else a new one (so a re-run does not keep adding addresses).
function Get-ReceiveAddress {
    try {
        $w = @(Invoke-DgbRpc 'listwallets')
        if ($w.Count -eq 0) { return '' }
        $name = "$($w[0])"
        try {
            $have = Invoke-DgbWalletRpc $name 'getaddressesbylabel' '["receive"]'
            $first = @($have.PSObject.Properties.Name) | Select-Object -First 1
            if ($first) { return $first }
        } catch {}   # no such label yet
        return "$(Invoke-DgbWalletRpc $name 'getnewaddress' '["receive","bech32"]')"
    } catch { Log "  (could not get a receive address: $($_.Exception.Message))" 'WARN'; return '' }
}

# ---------------------------------------------------------------------------
#  Programs and Features + Start-menu tools
# ---------------------------------------------------------------------------
$UninstallKey   = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\DigiByteFastSync'
$NodeUninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\DigiAssetWindows'
$ToolsFolder    = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\DigiByte Wallet Tools'
$InstalledScript = Join-Path $DigiByteDir 'install-digibyte.ps1'
$PowerShellExe  = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
# A DigiAsset node on this PC owns DigiByte's start-up, entry and tools.
function Test-NodeInstalled { return ((Test-Path $NodeUninstallKey) -or [bool](Get-ScheduledTask -TaskName 'DigiStampWallet' -ErrorAction SilentlyContinue)) }

# The folders this install used, for the tools and the uninstaller to find them again
# (both are space-free - checked at install).
function Get-ToolArgs {
    $a = "-DigiByteDir `"$DigiByteDir`""
    if ($DataDir -ne (Join-Path $DigiByteDir 'Data')) { $a += " -DataDir `"$DataDir`"" }
    if ($Headless) { $a += ' -Headless' }
    return $a
}
# Keep a copy of this script beside DigiByte: the Uninstall and Back up wallet tools run it.
function Save-InstalledScript {
    try {
        if ($PSCommandPath -and (Test-Path $PSCommandPath) -and ((Resolve-Path -LiteralPath $PSCommandPath).Path -ne $InstalledScript)) {
            Copy-Item -LiteralPath $PSCommandPath -Destination $InstalledScript -Force
        }
    } catch { Log "  (could not keep a copy of this script in $DigiByteDir : $($_.Exception.Message))" 'WARN' }
    return (Test-Path $InstalledScript)
}
function Register-UninstallEntry {
    try {
        $qt = Get-DigiByteQt
        $ver = ''
        try { $ver = [regex]::Match("$((Get-Item (Get-Digibyted)).VersionInfo.ProductVersion)", '\d+\.\d+\.\d+').Value } catch {}
        if (-not (Test-Path $UninstallKey)) { New-Item $UninstallKey -Force | Out-Null }
        $str = [ordered]@{
            DisplayName     = 'DigiByte Wallet Setup (fast-sync + auto-start)'
            DisplayVersion  = $(if ($ver) { "$ver (setup $SCRIPT_VERSION)" } else { $SCRIPT_VERSION })
            Publisher       = 'DigiAsset for Windows'
            InstallLocation = $DigiByteDir
            DisplayIcon     = "$qt,0"
            UninstallString = "`"$PowerShellExe`" -NoProfile -ExecutionPolicy Bypass -File `"$InstalledScript`" $(Get-ToolArgs) -Uninstall"
            URLInfoAbout    = 'https://github.com/chopperbriano/DigiAssetWindows'
            Comments        = "DigiByte Core set up and seeded by install-digibyte.ps1. Settings: $DgbConf"
        }
        foreach ($k in $str.Keys) { New-ItemProperty $UninstallKey -Name $k -Value $str[$k] -PropertyType String -Force | Out-Null }
        foreach ($k in 'NoModify', 'NoRepair') { New-ItemProperty $UninstallKey -Name $k -Value 1 -PropertyType DWord -Force | Out-Null }
        if (-not (Get-ItemProperty $UninstallKey -Name InstallDate -ErrorAction SilentlyContinue)) {
            New-ItemProperty $UninstallKey -Name InstallDate -Value (Get-Date -Format 'yyyyMMdd') -PropertyType String -Force | Out-Null
        }
        return $true
    } catch { Log "  (could not add the Programs and Features entry: $($_.Exception.Message))" 'WARN'; return $false }
}
function Set-ToolShortcuts {
    try {
        Ensure-Dir $ToolsFolder
        $shell = New-Object -ComObject WScript.Shell
        $np = Join-Path $env:SystemRoot 'System32\notepad.exe'
        $tools = @(
            @{ name = 'Edit DigiByte settings (digibyte.conf)'; exe = $np;            args = "`"$DgbConf`"";                                                                  icon = "$np,0" },
            @{ name = 'Back up wallet';                         exe = $PowerShellExe; args = "-NoProfile -ExecutionPolicy Bypass -File `"$InstalledScript`" $(Get-ToolArgs) -BackupWallet"; icon = "$(Get-DigiByteQt),0" },
            @{ name = 'Uninstall DigiByte Wallet Setup';        exe = $PowerShellExe; args = "-NoProfile -ExecutionPolicy Bypass -File `"$InstalledScript`" $(Get-ToolArgs) -Uninstall";    icon = "$env:SystemRoot\System32\shell32.dll,31" })
        foreach ($t in $tools) {
            $lnk = $shell.CreateShortcut((Join-Path $ToolsFolder ($t.name + '.lnk')))
            $lnk.TargetPath = $t.exe; $lnk.Arguments = $t.args; $lnk.WorkingDirectory = $DigiByteDir; $lnk.IconLocation = $t.icon
            $lnk.Save()
        }
        Log '  + Start menu: DigiByte Wallet Tools > edit settings, back up wallet, uninstall.' 'OK'
    } catch { Log "  (could not create the Start-menu tools: $($_.Exception.Message))" 'WARN' }
}

# Stop DigiByte over RPC and wait (a hard kill can mean a long chainstate rebuild).
function Stop-DigiByteClean {
    if (-not ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt'))) { return }
    Log '  stopping DigiByte cleanly (up to 5 min)...'
    try { Invoke-DgbRpc 'stop' | Out-Null } catch {}
    for ($w = 0; $w -lt 300 -and ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')); $w++) { Start-Sleep -Seconds 1 }
    if ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')) {
        Log '  DigiByte did not exit within 5 min - forcing it.' 'WARN'
        Get-Process digibyted, digibyte-qt -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 3
    }
}

# DigiByte Core's own uninstaller, with everything that is not the program (wallet,
# blockchain, settings, logs) moved out of its way first - same-disk moves, instant -
# and put back after. However that uninstaller treats its folder, they are untouched.
function Remove-DigiByteProgram {
    $entry = @(foreach ($root in 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*', 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*') {
        Get-ItemProperty $root -ErrorAction SilentlyContinue | Where-Object { $_.DisplayName -match '^DigiByte' -and $_.UninstallString -and $_.PSChildName -ne 'DigiByteFastSync' }
    }) | Where-Object { "$($_.InstallLocation)$($_.UninstallString)" -like "*$DigiByteDir*" } | Select-Object -First 1
    if (-not $entry) { Log "  DigiByte Core's own uninstall entry was not found - remove it from Settings > Apps if it is still there." 'WARN'; return }
    $cmd = "$($entry.UninstallString)"
    $m = [regex]::Match($cmd, '^\s*"([^"]+)"')
    $exe = if ($m.Success) { $m.Groups[1].Value } else { ($cmd.Trim() -split '\s+')[0] }
    if (-not (Test-Path $exe)) { Log "  DigiByte Core's uninstaller is missing ($exe) - remove it from Settings > Apps." 'WARN'; return }
    $instDir = Split-Path $exe -Parent
    $aside = "$($instDir.TrimEnd('\'))-kept-$(Get-Date -Format 'yyyyMMddHHmmss')"
    $moved = @()
    try {
        Ensure-Dir $aside
        foreach ($item in @(Get-ChildItem $instDir -Force -ErrorAction SilentlyContinue)) {
            if ($item.Name -in 'daemon', 'doc', 'share', 'uninstall.exe', 'digibyte-qt.exe', 'COPYING.txt', 'readme.txt', 'install-digibyte.ps1') { continue }
            Move-Item $item.FullName (Join-Path $aside $item.Name) -Force -ErrorAction Stop
            $moved += $item.Name
        }
    } catch {
        Log "  could not move the DigiByte data aside ($($_.Exception.Message)) - DigiByte Core is NOT uninstalled, to keep the wallet safe." 'ERROR'
        foreach ($n in $moved) { Move-Item (Join-Path $aside $n) (Join-Path $instDir $n) -Force -ErrorAction SilentlyContinue }
        Remove-Item $aside -Force -ErrorAction SilentlyContinue
        return
    }
    Log '  uninstalling DigiByte Core (program only)...'
    # _?= keeps an NSIS uninstaller in place, so -Wait really waits for it.
    try { Start-Process -FilePath $exe -ArgumentList "/S _?=$instDir" -Wait -ErrorAction Stop } catch { Log "  DigiByte Core's uninstaller failed: $($_.Exception.Message)" 'WARN' }
    Remove-Item (Join-Path $instDir 'uninstall.exe') -Force -ErrorAction SilentlyContinue
    Ensure-Dir $instDir
    foreach ($n in $moved) { Move-Item (Join-Path $aside $n) (Join-Path $instDir $n) -Force -ErrorAction SilentlyContinue }
    if (-not @(Get-ChildItem $aside -Force -ErrorAction SilentlyContinue).Count) { Remove-Item $aside -Force -ErrorAction SilentlyContinue }
    else { Log "  some DigiByte files could not be moved back - they are in $aside" 'WARN' }
    Remove-DefenderExclusion $instDir
    Remove-Item "$env:PUBLIC\Desktop\DigiByte Core.lnk" -Force -ErrorAction SilentlyContinue
    $gone = -not (Test-Path (Join-Path $instDir 'digibyte-qt.exe'))
    Log "  DigiByte Core $(if ($gone) { 'uninstalled' } else { 'uninstall did not finish - remove it from Settings > Apps' }); wallet + blockchain kept." $(if ($gone) { 'OK' } else { 'WARN' })
}

function Invoke-Uninstall {
    Log "===== DigiByte Wallet Setup - uninstall (script v$SCRIPT_VERSION) =====" 'STEP'
    if (Test-NodeInstalled) {
        Log 'The DigiAsset node on this PC uses this DigiByte. Uninstall the node instead: Settings > Apps > DigiAsset Node for Windows (it asks about DigiByte too). Nothing was changed.' 'ERROR'
        return
    }
    Write-Host ''
    Write-Host "Your DigiByte WALLET is always kept ($DataDir)." -ForegroundColor Green
    Write-Host ''
    $removeProgram = Confirm-Step '1) Uninstall the DigiByte Core program too?' $true
    $chainBytes = 0; try { $chainBytes = [int64](Get-ChildItem (Join-Path $DataDir 'blocks'), (Join-Path $DataDir 'chainstate') -Recurse -File -Force -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum } catch {}
    $removeChain = $false
    if ($chainBytes -gt 0) { $removeChain = Confirm-Step ("2) Delete the blockchain ({0:N1} GB)? Keeping it saves the download if you reinstall. Wallet files are kept either way." -f ($chainBytes / 1GB)) $false }
    if (-not (Confirm-Step 'Uninstall now?' $true)) { Log 'Cancelled - nothing was changed.' 'WARN'; return }

    $backups = @()
    if ($null -ne (Get-DigiByteProgress)) { $backups = @(Backup-WalletToDocuments) }
    if ($removeProgram -or $removeChain) {
        Stop-DigiByteClean
        if ($backups.Count -eq 0) { $backups = @(Copy-WalletFilesToDocuments) }
    }
    if (Get-ScheduledTask -TaskName $TaskWallet -ErrorAction SilentlyContinue) { Unregister-ScheduledTask -TaskName $TaskWallet -Confirm:$false -ErrorAction SilentlyContinue; Log "  removed start-up task $TaskWallet" 'OK' }
    foreach ($r in @(Get-NetFirewallRule -ErrorAction SilentlyContinue | Where-Object { $_.DisplayName -like 'DigiByte P2P (TCP *)' -or ($removeProgram -and $_.DisplayName -like 'DigiStamp allow DigiByte*') })) {
        Remove-NetFirewallRule -Name $r.Name -ErrorAction SilentlyContinue; Log "  removed firewall rule: $($r.DisplayName)" 'OK'
    }
    try {
        $col = (New-Object -ComObject HNetCfg.NATUPnP).StaticPortMappingCollection
        $ip = Get-LocalIPv4
        if ($col -and $ip) { $cur = $col.Item(12024, 'TCP'); if ($cur -and $cur.InternalClient -eq $ip) { $col.Remove(12024, 'TCP'); Log '  removed the UPnP router mapping for TCP 12024' 'OK' } }
    } catch {}
    if (Test-Path $ToolsFolder) { Remove-Item $ToolsFolder -Recurse -Force -ErrorAction SilentlyContinue; Log '  removed Start > DigiByte Wallet Tools' 'OK' }
    if ($removeProgram) { Remove-DigiByteProgram }
    if ($removeChain) {
        foreach ($d in 'blocks', 'chainstate', 'indexes') {
            $p = Join-Path $DataDir $d
            if (Test-Path $p) { Remove-Item $p -Recurse -Force -ErrorAction SilentlyContinue; Log "  deleted $p" 'OK' }
        }
    }
    Remove-Item $UninstallKey -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item $InstalledScript -Force -ErrorAction SilentlyContinue

    Write-Host ''
    Write-Host '============================================================' -ForegroundColor Green
    Write-Host ' DigiByte Wallet Setup has been uninstalled' -ForegroundColor Green
    Write-Host '============================================================' -ForegroundColor Green
    Write-Host "  Wallet        : KEPT in $DataDir" -ForegroundColor White
    if ($backups.Count) { Write-Host "  Wallet backup : $(Get-WalletBackupDir)" -ForegroundColor White }
    Write-Host "  Blockchain    : $(if ($removeChain) { 'deleted' } else { "kept in $DataDir" })" -ForegroundColor White
    Write-Host "  DigiByte Core : $(if ($removeProgram) { 'program uninstalled' } else { 'still installed (it no longer starts by itself at logon)' })" -ForegroundColor White
    Write-Host "  Settings      : $DgbConf (kept)" -ForegroundColor Gray
    Write-Host "  Log           : $LogFile" -ForegroundColor Gray
}

function Invoke-BackupWallet {
    Log "----- wallet backup (script v$SCRIPT_VERSION) -----" 'STEP'
    if (-not (Wait-ForDigiByteRpc 60)) { Log '  DigiByte is not running or still starting - open it, wait for its window, then try again.' 'ERROR'; return }
    $files = @(Backup-WalletToDocuments)
    if ($files.Count -eq 0) { return }
    Copy-WalletBackupToUsb $files
    Write-Host ''
    Write-Host "Saved in $(Get-WalletBackupDir). Keep a copy OFF this PC as well." -ForegroundColor Green
    try { Start-Process explorer.exe (Get-WalletBackupDir) } catch {}
}

# ---------------------------------------------------------------------------
#  Main
# ---------------------------------------------------------------------------

# Elevate first - we install software, write firewall rules, and register a task.
if (-not (Test-Admin)) {
    if ($PSCommandPath) {
        # -NoExit: the new window stays open at the end, so the summary (or an error) can be read.
        $fwd = "-NoExit -NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -DigiByteDir `"$DigiByteDir`" -DigiByteVersion `"$DigiByteVersion`" -SnapshotUrl `"$SnapshotUrl`""
        # Only forward -DataDir when it was actually set, so the elevated instance
        # still derives it from -DigiByteDir when the user didn't pick one.
        if ($DataDirExplicit) { $fwd += " -DataDir `"$DataDir`"" }
        foreach ($s in 'SkipSeed','Lean','Headless','NoStartOnLogon','NoUpnp','NoEncryptPrompt','Force','Uninstall','BackupWallet') {
            if ((Get-Variable $s -ValueOnly)) { $fwd += " -$s" }
        }
        Write-Host 'Requesting Administrator privileges...' -ForegroundColor Cyan
        Start-Process powershell.exe -Verb RunAs -ArgumentList $fwd
        return
    }
    throw 'Run this in an elevated (Administrator) PowerShell.'
}

if ($Uninstall) {
    # C:\DigiByte\logs is moved aside while DigiByte's uninstaller runs; log to %TEMP%.
    $LogDir = $env:TEMP; $LogFile = Join-Path $env:TEMP 'digibyte-uninstall.log'
    Invoke-Uninstall
    return
}
if ($BackupWallet) { Ensure-Dir $LogDir; Invoke-BackupWallet; return }

Ensure-Dir $Tmp
Ensure-Dir $LogDir

Log "===== DigiByte Core - install + configure + seed  (script v$SCRIPT_VERSION) =====" 'OK'

# The NSIS installer's /D= switch cannot be quoted, and DigiByte is launched with
# unquoted -datadir=/-conf= arguments. A path with a space silently truncates
# both, so refuse up front with a clear message instead of half-installing.
foreach ($pair in @(@{n='-DigiByteDir'; v=$DigiByteDir}, @{n='-DataDir'; v=$DataDir})) {
    if ($pair.v -match '\s') {
        throw "$($pair.n) '$($pair.v)' contains a space. DigiByte's silent installer and command line cannot handle that - use a path with no spaces (e.g. C:\DigiByte)."
    }
}

Log "  install dir : $DigiByteDir"
Log "  data dir    : $DataDir"
Log "  config      : $DgbConf"
Log "  log         : $LogFile"
Log "  mode        : $(if ($Headless) { 'headless daemon (digibyted)' } else { 'GUI wallet (digibyte-qt)' }), $(if ($Lean) { 'lean' } else { 'full service' }) node"

# --- 1. Install DigiByte Core ----------------------------------------------
$tag = "v$DigiByteVersion"
if (-not (Test-TagPublished $tag)) {
    $latest = Get-DigiByteLatestTag
    if ($latest) {
        Log "  DigiByte $tag isn't published - falling back to the current latest ($latest)." 'WARN'
        $tag = $latest
    } else {
        Log "  could not reach the GitHub release API - trying $tag directly." 'WARN'
    }
}
# Re-running on a box that already has DigiByte: never downgrade it (the
# maintenance updates of setup-digiasset may have moved it past the pin), and
# never install over a running wallet - the NSIS installer fails on its locked
# files. So: keep an equal-or-newer install; otherwise back up the wallets and
# stop DigiByte cleanly first, as the v9.26.6 upgrade notes ask.
$want = $tag.TrimStart('v')
$have = ''
$running = (Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')
if ($running) {
    try { $v = [int](Invoke-DgbRpc 'getnetworkinfo').version; if ($v -gt 0) { $have = "{0}.{1}.{2}" -f [math]::Floor($v / 10000), ([math]::Floor($v / 100) % 100), ($v % 100) } } catch {}
}
if (-not $have) {
    foreach ($exe in @((Get-Digibyted), (Get-DigiByteQt))) {
        if ($exe -and (Test-Path $exe)) {
            $have = [regex]::Match("$((Get-Item $exe).VersionInfo.ProductVersion) $((Get-Item $exe).VersionInfo.FileVersion)", '\d+\.\d+\.\d+').Value
            if ($have) { break }
        }
    }
}
# Smart App Control would block the installer and DigiByte itself: ask once, up front.
if ((Get-SmartAppControlState) -eq 1 -and -not (Disable-SmartAppControl)) {
    throw (Get-AvBlockMessage 'Smart App Control is on')
}
$keep = $false
try { if ($have) { $keep = ([version]$have -ge [version]$want) } } catch {}
if ($keep) {
    Step 1 "DigiByte Core $have is already installed (this script installs $want) - keeping it."
} else {
    Step 1 "Installing DigiByte Core $want$(if ($have) { " (replacing $have)" })..."
    if ($running) {
        # Back up every loaded wallet (backupwallet: consistent copy while running,
        # an encrypted wallet's copy stays encrypted), then stop via RPC and wait.
        $bdir = Join-Path $DigiByteDir 'wallet-backups'
        try {
            Ensure-Dir $bdir
            $cfg = Read-Conf $DgbConf
            $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
            $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
            foreach ($w in @(Invoke-DgbRpc 'listwallets')) {
                $name = if ("$w") { "$w" } else { 'default' }
                $dest = Join-Path $bdir ("{0}-before-v{1}-{2:yyyyMMdd-HHmmss}.dat" -f ($name -replace '[^A-Za-z0-9_.-]', '_'), $want, (Get-Date))
                $body = '{"jsonrpc":"1.0","id":"bk","method":"backupwallet","params":["' + ($dest -replace '\\', '\\') + '"]}'
                try {
                    Invoke-RestMethod -Uri ("http://127.0.0.1:$port/wallet/" + [uri]::EscapeDataString("$w")) -Method Post -ContentType 'text/plain' -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 60 -Body $body | Out-Null
                    Log "  wallet '$name' backed up -> $dest" 'OK'
                } catch { Log "  wallet '$name' backup FAILED: $($_.Exception.Message)" 'WARN' }
            }
        } catch { Log "  wallet backup skipped: $($_.Exception.Message)" 'WARN' }
        Log '  stopping DigiByte cleanly (up to 5 min)...'
        try { Invoke-DgbRpc 'stop' | Out-Null } catch {}
        for ($w = 0; $w -lt 300 -and ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')); $w++) { Start-Sleep -Seconds 1 }
        if ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')) {
            Log '  DigiByte did not exit within 5 min - forcing it.' 'WARN'
            Get-Process digibyted, digibyte-qt -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
            Start-Sleep -Seconds 3
        }
    }
    Install-DigiByteBinaries (Resolve-DigiByteAsset $tag)
}

# --- 2. Configure -----------------------------------------------------------
Step 2 'Writing digibyte.conf...'
$rpc = Write-DigiByteConf
Protect-SecretFile $DgbConf

# --- 3. Seed ----------------------------------------------------------------
# MUST happen before the first launch: extracting blocks\ + chainstate\ under a
# running DigiByte would corrupt the database it has open.
$seedHeight = $null
$hadChain = Test-Path (Join-Path $DataDir 'blocks')
if ($SkipSeed) {
    Step 3 'Skipping the snapshot (-SkipSeed) - DigiByte will sync from genesis.'
} else {
    Step 3 'Seeding the blockchain from a snapshot (skips days of syncing)...'
    $seedHeight = Restore-Snapshot
    # Seeding was wanted and didn't happen (disk, download, checksum - the reason is
    # logged above): don't quietly start a sync from genesis that takes days. Ask;
    # unattended (-Force) runs keep the old behaviour and sync normally.
    if (-not $hadChain -and -not $seedHeight -and [Environment]::UserInteractive -and -not $Force) {
        Write-Host ''
        Log '  The snapshot could NOT be used (the reason is in the lines above).' 'WARN'
        if (-not (Confirm-Step '  Start DigiByte anyway and sync from scratch? That takes days.' $false)) {
            throw "Stopped before starting DigiByte, so nothing was synced from scratch. Fix what the log above says, then run the same one-liner again - it skips what is already done. Log: $LogFile"
        }
    }
}

# --- 4. Network -------------------------------------------------------------
Step 4 'Opening the local firewall for DigiByte P2P...'
Open-Port 'DigiByte P2P (TCP 12024)' TCP 12024
$upnpOk = $false
if ($NoUpnp) { Log '  UPnP skipped (-NoUpnp).' }
else         { $upnpOk = Invoke-UpnpForward }

# --- 5. Start ---------------------------------------------------------------
Step 5 'Starting DigiByte...'
Repair-DigiByteLaunch
if (Get-ScheduledTask -TaskName 'DigiStampWallet' -ErrorAction SilentlyContinue) {
    # A DigiAsset node on this PC already starts DigiByte at logon; a second task
    # would race it and show DigiByte's "cannot obtain a lock" error.
    Log "  the DigiAsset node's 'DigiStampWallet' task already starts DigiByte at logon - not adding another." 'OK'
    Get-ScheduledTask -TaskName $TaskWallet -ErrorAction SilentlyContinue | Unregister-ScheduledTask -Confirm:$false -ErrorAction SilentlyContinue
} elseif (-not $NoStartOnLogon) {
    Register-LogonTask
    Log "  + registered '$TaskWallet' - DigiByte starts automatically at logon." 'OK'
} else {
    Log '  auto-start at logon NOT registered (-NoStartOnLogon).' 'WARN'
}
$started = Start-DigiByteWallet
$rpcUp = $false
$backups = @(); $receive = ''
if ($started) {
    Log '  DigiByte launched; waiting for its RPC to answer (up to 5 minutes)...'
    if (Wait-ForDigiByteRpc 300) {
        $rpcUp = $true
        Log '  RPC is up.' 'OK'
        Ensure-DigiByteWallet
        Protect-Wallet
        Log '  wallet: checking it opens at start-up and saving a backup...' 'STEP'
        Confirm-WalletAutoLoad | Out-Null
        $receive = Get-ReceiveAddress
        $backups = @(Backup-WalletToDocuments)
    } else {
        Log '  RPC did not answer yet. On a seeded node the first start verifies the' 'WARN'
        Log '  snapshot, which can take a while - this is normal. It will come up.' 'WARN'
    }
} else {
    Log '  could not find the DigiByte executable to start - launch it manually.' 'ERROR'
}

# --- 6. Programs and Features + Start menu ----------------------------------
Step 6 'Adding DigiByte Wallet Setup to Programs and Features + the Start menu...'
$listed = $false
if (Test-NodeInstalled) {
    Log "  the DigiAsset node on this PC lists and uninstalls DigiByte with itself - nothing to add." 'OK'
} elseif (Save-InstalledScript) {
    $listed = Register-UninstallEntry
    Set-ToolShortcuts
    if ($listed) { Log "  listed in Programs and Features as 'DigiByte Wallet Setup (fast-sync + auto-start)'." 'OK' }
}

# --- 7. Summary -------------------------------------------------------------
$prog = Get-DigiByteProgress
$blocks = $null
try { $blocks = (Invoke-DgbRpc 'getblockchaininfo').blocks } catch {}

Write-Host ''
$hc = if ($rpcUp) { 'Green' } else { 'Yellow' }
$headline = if ($rpcUp) { ' DigiByte Core is installed, configured, and running' }
            elseif ($started) { ' DigiByte Core is installed and starting (still loading)' }
            else { ' DigiByte Core is installed - but it is NOT running yet' }
Write-Host '=============================================================' -ForegroundColor $hc
Write-Host $headline -ForegroundColor $hc
Write-Host '=============================================================' -ForegroundColor $hc
Write-Host ''
Write-Host "  Program      : $DigiByteDir"
Write-Host "  Blockchain   : $DataDir"
Write-Host "  Wallets      : $(Join-Path $DataDir 'wallets')"
Write-Host "  Config       : $DgbConf"
Write-Host "  RPC          : 127.0.0.1:$RpcPort  (user '$($rpc.user)' - local only, never port-forward this)"
if ($seedHeight)      { Write-Host "  Seeded to    : block $('{0:N0}' -f $seedHeight)" -ForegroundColor Cyan }
if ($null -ne $blocks){ Write-Host "  Current block: $('{0:N0}' -f [int]$blocks)" }
if ($null -ne $prog)  { Write-Host ("  Sync         : {0:P2} complete" -f $prog) }
Write-Host "  P2P 12024    : local firewall open$(if ($upnpOk) { '; router forwarded via UPnP' } else { '; forward TCP 12024 on your router to accept inbound peers' })"
Write-Host ''
Write-Host '  Your wallet:' -ForegroundColor Cyan
$wl = @(); try { $wl = @(Invoke-DgbRpc 'listwallets') } catch {}
$enc = $false; try { $enc = ($null -ne (Invoke-DgbRpc 'getwalletinfo').unlocked_until) } catch {}
if ($wl.Count -gt 0) {
    Write-Host ("   [OK]   '{0}' is open{1}" -f $(if ("$($wl[0])") { "$($wl[0])" } else { 'default' }), $(if ($enc) { ', ENCRYPTED' } else { ', not encrypted' })) -ForegroundColor Green
    if (Test-WalletAutoLoad "$($wl[0])") { Write-Host '   [OK]   it opens every time DigiByte starts' -ForegroundColor Green }
    else { Write-Host '   [WARN] it may not open by itself after a restart - File > Open Wallet if it is missing' -ForegroundColor Yellow }
} else { Write-Host '   [WARN] no wallet open yet - DigiByte is still starting; run this one-liner again once its window is up' -ForegroundColor Yellow }
if ($receive) { Write-Host "   Receive DGB at: $receive" -ForegroundColor Cyan }
if ($backups.Count) { Write-Host "   [OK]   backed up to $(Get-WalletBackupDir)" -ForegroundColor Green }
else { Write-Host '   [WARN] not backed up yet - Start > DigiByte Wallet Tools > Back up wallet' -ForegroundColor Yellow }
Write-Host ''
Write-Host '  Settings + uninstall:' -ForegroundColor Cyan
if (Test-NodeInstalled) {
    Write-Host '   * Managed by the DigiAsset node: Start > DigiAsset for Windows (settings, backup, uninstall).'
} else {
    Write-Host "   * Edit $DgbConf : Start > DigiByte Wallet Tools > Edit DigiByte settings,"
    Write-Host '     then close and reopen DigiByte to apply it.'
    Write-Host "   * Uninstall: Settings > Apps > 'DigiByte Wallet Setup (fast-sync + auto-start)'. Your wallet is always kept."
}
Write-Host ''
Write-Host '  What happens now:' -ForegroundColor Cyan
if (-not $started) {
    Write-Host '   * Start DigiByte from the Start menu, or run this one-liner again. The log says what went wrong.' -ForegroundColor Yellow
} elseif ($seedHeight) {
    Write-Host '   * DigiByte is verifying the snapshot, then syncing only the recent blocks.'
    Write-Host '     Expect minutes-to-hours, not the days a sync from genesis takes.'
} elseif ($hadChain) {
    Write-Host '   * DigiByte carries on from the blockchain already on this PC.'
} else {
    Write-Host '   * DigiByte is syncing the chain from scratch. This takes days - leave it running.'
}
if ($started -and -not $rpcUp) {
    Write-Host '   * Its first start checks the whole chain, which can take 10-30 minutes before'
    Write-Host '     the window shows progress. That is normal - leave it running.'
}
if (Get-ScheduledTask -TaskName 'DigiStampWallet' -ErrorAction SilentlyContinue) { Write-Host "   * It starts automatically at every logon (the DigiAsset node's task)." }
elseif (-not $NoStartOnLogon) { Write-Host "   * It starts automatically at every logon (task '$TaskWallet')." }
if (-not $Headless) { Write-Host '   * Sync progress: the bar at the bottom of the DigiByte window (Window > Information).' }
Write-Host ''
Write-Host '  IMPORTANT:' -ForegroundColor Yellow
if ($backups.Count) { Write-Host "   * Copy $(Get-WalletBackupDir) OFF this PC (USB stick, another computer)." }
else { Write-Host '   * Back up your wallet (Start > DigiByte Wallet Tools > Back up wallet) and keep a copy' }
Write-Host '     A backup only on this disk is lost with the disk - and so are the coins.'
if ($enc) { Write-Host '   * The wallet is ENCRYPTED: keep the passphrase written down. Lose it and the coins are gone.' }
else { Write-Host '   * Encrypt the wallet if you skipped it: Settings > Encrypt Wallet.' }
Write-Host "   * Do NOT set txindex=0 or prune=1 in $DgbConf - either one throws away the"
Write-Host '     seeded data and forces a full resync.'
Write-Host ''
Write-Host "  Log: $LogFile"
Write-Host ''

Copy-WalletBackupToUsb $backups   # asks only when a USB drive is plugged in
Log "Done (script v$SCRIPT_VERSION)." 'OK'
