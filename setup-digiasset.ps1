<#
.SYNOPSIS
    One script that installs AND maintains a full DigiAsset for Windows node on a
    fresh PC, then keeps it updated and healthy on every restart.

    Stack it sets up (all automatic, all start when you log in):
      * DigiByte Core wallet (digibyte-qt) -> C:\DigiByte   (blockchain + RPC)
      * IPFS Desktop (tray icon, bundles kubo) -> installed for your Windows user
      * DigiAsset for Windows node         -> C:\DigiAssetWindows  (the node + dashboard)

.DESCRIPTION
    THREE MODES in one file: Install, Service (maintenance) and LaunchNode (logon).

    -Mode Install  (default, run it yourself the first time - and safe to re-run)
        ALL QUESTIONS UP FRONT, then walk away. Three things are asked before any
        download starts, because only you can answer them:
          * payout address    - press ENTER to have one created in the DigiByte
                                wallet this sets up on your PC (on a re-run, ENTER
                                keeps the address already configured), or paste one
                                you control. Pre-answer with -PayoutAddress.
                                A created address can be standard (dgb1q...) or
                                Taproot (dgb1p...); -PayoutAddressType Taproot
                                pre-answers that.
          * auto-login        - offers Sysinternals Autologon so the node comes back
                                after a reboot. Optional; -SkipAutologon skips it.
          * wallet encryption - offered with the passphrase collected now and
                                applied near the end, once a wallet exists.
                                -EncryptWallet pre-answers yes, -NoEncryptPrompt
                                skips the offer.

        Nothing after that point interrupts you. Everything else is worked out
        rather than asked, because the answer is measurable or the default is
        right for anyone who is not running their own pool:
          * full vs lean    - chosen from free disk space. Override with -Lean.
          * pool URL        - the default is right unless you run your own pool.
          * firewall        - every listening program is pre-authorized BEFORE
                              it first starts, so Windows never raises its
                              "allow this app?" alert.

        Downloads and installs DigiByte Core (pinned to 9.26.7 by
        -DigiByteVersion; never downgrades a newer one), IPFS Desktop (at least
        0.50.1 by -IpfsDesktopVersion; IPFS Desktop updates itself after that)
        and the latest DigiAsset for Windows release. On a fresh install it
        fast-syncs from the published snapshot when there is room for it. Then
        writes every config file, opens the local firewall, registers the logon
        tasks, tests internet reachability, installs itself as a maintenance
        task, and saves the next steps to "DigiAsset - next steps.txt" on the desktop.

    -Mode Service  (runs itself at every boot and every 6 hours, as SYSTEM)
        Non-interactive. Updates DigiByte Core and DigiAsset for Windows to their
        latest releases (wallets backed up, clean stops, verified downloads),
        refreshes the helper scripts and config defaults, repairs the start-up
        tasks, and health-checks the stack. IPFS Desktop is a per-user install
        that updates itself; the logon launcher repairs or upgrades it. Only pops
        a Windows alert if something stays broken. Logged to C:\DigiAssetWindows\logs.
        Runs the admin-only copy of this script in C:\DigiAssetWindows\maintenance\
        and keeps everything it runs or trusts writable by administrators only (see
        Protect-InstallDirs); a release is only used if its signed SHA256SUMS names
        that release and it is not older than the one installed.

    -Mode LaunchNode  (the logon task, as your user)
        Starts the DigiByte wallet, IPFS Desktop and the node in order and keeps
        all three running for the session.

    -Mode Repair  (one-off, on a node installed by an older version)
        Applies the DigiByte launch and file-permission fixes now, without
        waiting for the maintenance run and without updating anything else:
        digibyte.conf and config.cfg editable by the node's user, DigiByte-Qt
        opening C:\DigiByte\Data with our settings however it is started.

.USAGE
    Right-click > Run with PowerShell (it will ask for Administrator), or:
      powershell -ExecutionPolicy Bypass -File .\setup-digiasset.ps1

    One-liner (paste into an Administrator PowerShell):
      iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"

.NOTES
    DigiByte's first blockchain sync takes hours and runs in the background.
    Re-running Install is safe; it skips anything already done.
#>
[CmdletBinding()]
param(
    [ValidateSet('Install','Service','LaunchNode','Repair','SetPorts','Check')]
    [string]$Mode           = 'Install',
    [string]$DigiByteDir    = 'C:\DigiByte',
    [string]$DigiAssetDir   = 'C:\DigiAssetWindows',
    [string]$PayoutAddress  = '',
    # Kind of address made when setup creates the payout address in the wallet:
    # Standard (dgb1q..., SegWit) or Taproot (dgb1p...). Both sit in the same wallet
    # behind the same keys; the choice is the owner's. Asked during Install if not given.
    [ValidateSet('', 'Standard', 'Taproot')]
    [string]$PayoutAddressType = '',
    [string]$PoolServer     = 'https://pool.digistamp.co',
    # Pinned baseline versions used for a FIRST install. Service mode then
    # tracks the latest releases and updates past these. If a pinned version
    # isn't published yet, the installer falls back to the current latest.
    [string]$DigiByteVersion = '9.26.7',
    # Minimum IPFS Desktop version. A fresh install gets exactly this release; an
    # existing install OLDER than this is upgraded in place (by the installer and by
    # the node's logon task, which runs as the user - IPFS Desktop is a per-user
    # install, so the SYSTEM maintenance task can't). A newer copy (IPFS Desktop
    # auto-updates itself) is left alone - this is a floor, never a downgrade.
    [string]$IpfsDesktopVersion = '0.50.1',
    # Fast-sync snapshot manifest (snapshot.json) URL. If set, a FRESH install
    # downloads + verifies + extracts a pre-synced DigiByte blockchain + chain.db
    # so it skips the ~week-long sync. Overrides $DefaultSnapshotUrl below.
    [string]$SnapshotUrl = '',
    # By default the GUI apps (DigiByte wallet, IPFS Desktop, node dashboard)
    # auto-start when you log in. Pass -NoStartOnLogon to install them but NOT
    # register the logon auto-start (you'd start them by hand).
    [switch]$NoStartOnLogon,
    # -Lean: build a leaner DigiByte node that skips the OPTIONAL service indexes
    # (coinstatsindex, block/bloom filters, digidollar stats) to save disk + CPU.
    # Default (omit) = full public service node, unless free disk space says lean.
    [switch]$Lean,
    # -NoUpnp: skip the automatic router port-forward (UPnP) attempt.
    [switch]$NoUpnp,
    # -NoEncryptPrompt: do not offer wallet encryption at all during setup.
    [switch]$NoEncryptPrompt,
    # -EncryptWallet: skip the yes/no and go straight to asking for a passphrase.
    # An interactive install already offers encryption up front (see
    # Get-InstallAnswers), so this only pre-answers that question.
    [switch]$EncryptWallet,
    # -SkipAutologon: don't offer Windows auto-login during install (it is only ever
    # recommended, never forced). Without it the apps start only when someone logs
    # in, so a reboot (Windows Update!) leaves the node down until then.
    [switch]$SkipAutologon,
    # -Mode SetPorts (or a fresh install): the IPFS swarm port (default 4001) and the
    # DigiByte P2P port (default 12024) - e.g. for a second node behind the same router.
    # 0 = leave it as it is.
    [int]$IpfsPort = 0,
    [int]$DigiBytePort = 0
)

$ErrorActionPreference = 'Stop'
# IPFS (kubo) answers 403 Forbidden to a POST whose User-Agent starts with "Mozilla" (its
# guard against web pages calling the API), and Windows PowerShell's default User-Agent
# does - so every web call here identifies itself as this script instead.
$PSDefaultParameterValues['Invoke-RestMethod:UserAgent'] = 'DigiAssetWindows-scripts'
$PSDefaultParameterValues['Invoke-WebRequest:UserAgent'] = 'DigiAssetWindows-scripts'
# Invoke-WebRequest in Windows PowerShell 5.1 redraws a progress bar per chunk, which
# slows every download dramatically (DigiByte, IPFS Desktop, VC++, the snapshot
# fallback). The long steps report progress themselves with Write-Progress.
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

# ---------------------------------------------------------------------------
#  Constants
# ---------------------------------------------------------------------------
$SCRIPT_VERSION = '2.46.0'
$Repo           = 'chopperbriano/DigiAssetWindows'
$RawScriptUrl   = "https://raw.githubusercontent.com/$Repo/master/setup-digiasset.ps1"
# Public half of the release signing key (tools\release-key.ps1). Every update
# this script installs - the node exes, web.zip, the pool server, this script and
# the node tools - must be listed in a SHA256SUMS whose signature (SHA256SUMS.sig)
# verifies against this key. Replacing files on a GitHub release is then not
# enough to push code to nodes; it takes the private key, which never leaves
# the release PC.
$ReleasePublicKey = '<RSAKeyValue><Modulus>s/xQsmSkcWTLaVt7oz71hZYUeNQNEGw83gMh502QSS9ULT8wU7sNTfj32Bb4KaWZTrjg2Mz4lTUbexeV/3/A7OX/MRRrSHbOksP0uvdMgfMZUveTG+pFc9PTOvMEvT4OUOYX+Et4GDlYhoZL6Xo/bI4I9fb8Hssi/AIE/ifzmzq1Wjob/+Q/8/940ehZo5MYY35Q9MNiHyTogprjlVo2uMIYH8h3ZJFLXpJArM58NRGxTwS/HeAA62nQGxeXd+Z+3pyJeZDZy08IrrOcJxrIKgFY+/vdeJF4DtZg+roEz2k8jxBQG9IuN25lQN68rz66qmzIlfhCeO1DodVprgFQKg5VoZ7O6JnzjHb1Zz/z7w+3uh/JltSBUoWL10rLAigT92Wyg5U/7ZYQzoaypWkIm65au4MeDhj0bl3TfLIuX+vb3Q5VQ82WJHkc416BpjzpqSxm1EmGaDj6NyAm9hmY83xs+poRtBP6TgF9XreDXPfTWiD9xsYbyWJgC6Qsm4+F</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>'
# Fast-sync snapshot manifest (snapshot.json on your Cloudflare R2). Set this to
# your public URL to turn fast-sync ON for everyone; leave '' to sync normally.
# The -SnapshotUrl parameter overrides it. Until the snapshot files are uploaded,
# a fetch just fails and the installer syncs normally (safe).
$DefaultSnapshotUrl = 'https://pub-bd3f441e6b464d499ba583016accfa01.r2.dev/snapshot.json'

$DgbData        = Join-Path $DigiByteDir  'Data'          # blockchain (blocks/chainstate/wallets)
# DigiByte ships a win64 NSIS installer (not a zip). After a silent install the
# daemon lands at <DigiByteDir>\daemon\digibyted.exe; we discover the real path
# at install time and remember it here (see Get-Digibyted).
$DgbExeMarker   = Join-Path $DigiAssetDir 'state\digibyted-path.txt'
$DgbExeDefault  = Join-Path $DigiByteDir  'daemon\digibyted.exe'
$NodeExe        = Join-Path $DigiAssetDir 'DigiAssetWindows.exe'
$PoolExe        = Join-Path $DigiAssetDir 'DigiAssetPoolServer.exe'  # present only on a pool box
# Legacy headless-kubo paths. Nothing installs or runs these any more (IPFS
# Desktop bundles its own kubo + repo), but the names are kept so the upgrade
# cleanup below can find what an older install left on disk.
$LegacyIpfsRepo = Join-Path $DigiAssetDir 'ipfs-repo'
$NodeConfig     = Join-Path $DigiAssetDir 'config.cfg'
$DgbConf        = Join-Path $DigiByteDir  'digibyte.conf'  # conf lives in C:\DigiByte (NOT in Data)
$LogDir         = Join-Path $DigiAssetDir 'logs'
$LogFile        = Join-Path $LogDir       'setup.log'
$StateFile      = Join-Path $DigiAssetDir 'state\versions.json'
# The handy copy next to the node (what people run by hand). Kept current, and
# locked against writes by non-admins, but no task runs it any more - see $SysScript.
$InstalledScript= Join-Path $DigiAssetDir 'setup-digiasset.ps1'
# What SYSTEM runs or trusts lives in a folder only SYSTEM and Administrators can
# write to (Lock-AdminDir). The node folder itself must stay writable by the node's
# user - the node writes chain.db, its logs and config.cfg there - so anything SYSTEM
# executes or reads as trusted (this script, downloads before they are verified and
# installed, installers it launches) cannot live directly in it: the user could swap
# the file, or plant a DLL beside an exe. Same volume as the node folder, so a
# verified file is moved into place by a rename that keeps its locked ACL.
$SysDir         = Join-Path $DigiAssetDir 'maintenance'
$SysScript      = Join-Path $SysDir 'setup-digiasset.ps1'   # what the maintenance + logon tasks run
$SysTmp         = Join-Path $SysDir 'tmp'
# Downloads: the locked folder when elevated (the maintenance task, the installer).
# The logon launcher of a standard user can't write there; the only download it
# makes is an IPFS Desktop upgrade it runs as that same user, so its own %TEMP% is
# the right place for it.
$Tmp = $SysTmp
try {
    $curId = [Security.Principal.WindowsIdentity]::GetCurrent()
    if (-not ([Security.Principal.WindowsPrincipal]$curId).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        $Tmp = Join-Path $env:TEMP 'digiasset-setup'
    }
} catch {}
# Which release is installed: state\versions.json 'digiasset' and this file. The
# manual updaters (update-node.ps1, update-binaries.ps1) read and write both too;
# the newer of the two counts.
$InstalledTagFile = Join-Path $DigiAssetDir '.installed-tag'
# Every release after this one has a "# release <tag>" line in its signed
# SHA256SUMS (tools\stage-release.ps1). A signed SHA256SUMS WITHOUT that line is
# only accepted for a release up to this tag - otherwise an old signed SHA256SUMS
# re-published under a new tag would roll nodes back to the old release.
$LastUntaggedRelease = 'v0.3.3-win.155'

$TaskDigiByte   = 'DigiStampDigiByte'   # legacy headless task (removed on upgrade)
$TaskIpfs       = 'DigiStampIPFS'       # legacy headless task (removed on upgrade)
$TaskWallet     = 'DigiStampWallet'     # DigiByte GUI wallet, visible at logon
$TaskNode       = 'DigiStampNode'       # DigiAsset node dashboard, visible at logon
$TaskMaint      = 'DigiStampMaintenance'

# Node service level. $true = lean (skip optional service indexes). Set from the
# -Lean switch and/or the interactive prompt; read by Write-DigiByteConf.
$script:LeanNode = [bool]$Lean
# Wallet passphrase collected UP FRONT by Get-InstallAnswers and applied in step 3,
# once DigiByte Core exists and has a wallet to encrypt. Held as a SecureString and
# converted to plaintext only at the moment it is handed to encryptwallet - the
# install runs for 20-40 minutes between the question and its use. $null means the
# operator declined, or this is a non-interactive run.
$script:WalletPassphrase = $null

# GUI apps. IPFS Desktop (Electron) installs per-user and registers its own
# login auto-start; it exposes the same :5001 API the node uses.
$IpfsDesktopRepo = 'ipfs/ipfs-desktop'
$IpfsDesktopExe  = Join-Path $env:LOCALAPPDATA 'Programs\IPFS Desktop\IPFS Desktop.exe'

# Ports we open on the LOCAL firewall (the router forward is 4001 only).
$RpcPort        = 14022

# ---------------------------------------------------------------------------
#  Logging + alerting
# ---------------------------------------------------------------------------
function Ensure-Dir($p) { if ($p -and -not (Test-Path $p)) { New-Item -ItemType Directory -Force -Path $p | Out-Null } }

function Log {
    param([string]$Message, [string]$Level = 'INFO')
    try {
        Ensure-Dir $LogDir
        # Rotate at ~1 MB, keep one previous.
        if ((Test-Path $LogFile) -and ((Get-Item $LogFile).Length -gt 1MB)) {
            Copy-Item $LogFile "$LogFile.1" -Force -ErrorAction SilentlyContinue
            Clear-Content $LogFile -ErrorAction SilentlyContinue
        }
        $line = ('{0}  [{1}] {2}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $Level, $Message)
        Add-Content -Path $LogFile -Value $line -Encoding UTF8
    } catch {}
    $color = switch ($Level) { 'ERROR' {'Red'} 'WARN' {'Yellow'} 'OK' {'Green'} 'STEP' {'Cyan'} default {'Gray'} }
    Write-Host $Message -ForegroundColor $color
}

function Step($n, $msg) { Log ("[$n] $msg") 'STEP' }

# Pop a visible Windows alert (all sessions) AND log it. Used only when
# aggressive auto-heal has already failed.
function Alert([string]$msg) {
    Log ("ALERT: $msg") 'ERROR'
    try {
        # msg.exe takes a single-line message as its last arg, so keep it short
        # and put the detail in the log + the desktop breadcrumb below.
        $oneLine = ('DigiAsset node needs attention - see {0}' -f $LogFile)
        Start-Process -FilePath 'msg.exe' -ArgumentList @('*', '/TIME:120', $oneLine) -WindowStyle Hidden -ErrorAction SilentlyContinue
    } catch {}
    # Also drop a breadcrumb on the public desktop so it can't be missed.
    try {
        $pub = Join-Path ([Environment]::GetFolderPath('CommonDesktopDirectory')) 'DigiAsset - ACTION NEEDED.txt'
        Set-Content -Path $pub -Value "$([DateTime]::Now)`r`n$msg`r`n`r`nLog: $LogFile" -Encoding UTF8 -ErrorAction SilentlyContinue
    } catch {}
}

# ---------------------------------------------------------------------------
#  Small helpers
# ---------------------------------------------------------------------------
function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Test-IsSystem { try { return [Security.Principal.WindowsIdentity]::GetCurrent().IsSystem } catch { return $false } }

function Invoke-GitHubApi($url) {
    return Invoke-RestMethod -Uri $url -TimeoutSec 30 -Headers @{
        'User-Agent' = 'digiasset-setup'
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

function Get-Sha512Hex($file) { (Get-FileHash -Path $file -Algorithm SHA512).Hash.ToLower() }

# Lock a secret-bearing config (RPC password, wallet passphrase, peer token) down
# to SYSTEM + Administrators only, so a standard local user can't read the
# credentials out of C:\DigiByte or C:\DigiAssetWindows. (B-INST7)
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

# Close an install folder to other local accounts. A folder made directly under C:\
# inherits "Authenticated Users: Modify" from the drive root, so ANY signed-in account
# could replace setup-digiasset.ps1 or digibyted.exe - and the maintenance task runs
# the one and restarts the other as SYSTEM. New ACL: SYSTEM + Administrators full
# control, the node's own user(s) Modify (the node and DigiByte-Qt run as them and
# write here), everyone else read-only. Only touches a folder that everyone can
# write to today, so a folder the operator already locked down (or one inside
# Program Files) is left exactly as it is. Secret files keep their own tighter ACL
# (Protect-SecretFile removed their inheritance, so this doesn't loosen them).
function Protect-InstallDir($dir) {
    if (-not $dir -or -not (Test-Path $dir)) { return }
    if (-not (Test-Admin)) { return }
    if (Test-ReparsePoint (Get-Item -LiteralPath $dir -Force)) { Log "  ($dir is a link - its permissions are left alone)" 'WARN'; return }
    try {
        # Everyone, Authenticated Users, Users, Interactive
        $open = @('S-1-1-0', 'S-1-5-11', 'S-1-5-32-545', 'S-1-5-4')
        # Write bits only: Modify and FullControl also carry the read bits, which
        # would make plain read access look like write access.
        $writeBits = [Security.AccessControl.FileSystemRights]'CreateFiles, AppendData, WriteExtendedAttributes, WriteAttributes, Delete, DeleteSubdirectoriesAndFiles, ChangePermissions, TakeOwnership'
        $acl = Get-Acl -LiteralPath $dir
        $exposed = $false
        foreach ($rule in $acl.Access) {
            if ($rule.AccessControlType -ne 'Allow') { continue }
            try { $sid = $rule.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value } catch { continue }
            if ($open -contains $sid -and ($rule.FileSystemRights -band $writeBits)) { $exposed = $true; break }
        }
        if (-not $exposed) { return }
        $owners = @(Get-NodeOwnerSids | Where-Object { $_ -and $_ -ne 'S-1-5-18' })
        if ($owners.Count -eq 0) {
            # Without the node's own user the node could no longer write its database.
            Log "  (left permissions on $dir open: could not tell which account runs the node)" 'WARN'
            return
        }
        $grant = @('*S-1-5-18:(OI)(CI)(F)', '*S-1-5-32-544:(OI)(CI)(F)', '*S-1-5-32-545:(OI)(CI)(RX)')
        foreach ($sid in $owners) { $grant += "*${sid}:(OI)(CI)(M)" }
        icacls $dir /inheritance:r /grant:r @grant 2>&1 | Out-Null
        # Owner too: an owner can always rewrite the ACL, and whoever made the folder
        # first (on a fresh PC, possibly not us) owns it.
        if ($LASTEXITCODE -eq 0) { icacls $dir /setowner '*S-1-5-32-544' 2>&1 | Out-Null }
        if ($LASTEXITCODE -eq 0) { Log "  locked $dir to SYSTEM, Administrators and the node's user (other accounts read-only)" 'OK' }
        else { Log "  (could not restrict permissions on $dir - icacls exit $LASTEXITCODE)" 'WARN' }
    } catch { Log "  (could not restrict permissions on ${dir}: $($_.Exception.Message))" 'WARN' }
}

# --- Admin-only files and folders --------------------------------------------
# The node's user keeps Modify on the node folder (the node writes chain.db, logs,
# config.cfg, its caches there) and on the DigiByte data folder. Everything the
# SYSTEM maintenance task executes or trusts is kept where only SYSTEM and
# Administrators can write:
#   <node>\maintenance\           this script (the tasks run it) + tmp\ (downloads,
#                                 verified there, installers launched from there)
#   <node>\state\, <node>\web\    setup's state (incl. the digibyted path) / web console
#   <node>\*.exe, *.ps1, .installed-tag   explicit admin-only ACL on each file: the
#                                 user can neither change nor delete them (Modify on
#                                 the folder does not include "delete child")
#   <DigiByte>\ (program files)   admin-only; the user keeps Modify on Data\ and
#                                 wallet-backups\ only
# SYSTEM no longer runs any exe from the node folder (where the user could plant a
# DLL): the node is stopped over its RPC, and a pool server restarted after an
# update is started as the node's user.
$TrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')   # SYSTEM, Administrators, TrustedInstaller
# Rights that let a principal change an object: write/append data (= create files /
# folders on a directory), write attributes, delete (child), change permissions or
# owner, and the generic write/all bits that inherit-able ACEs can carry.
$WriteMask = [int64](0x2 -bor 0x4 -bor 0x10 -bor 0x40 -bor 0x100 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000)

function Test-ReparsePoint($item) { return ($item -and [bool]($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) }

# Remove a junction or symlink AS A LINK - what it points at is not touched. Never
# Remove-Item -Recurse on a folder another account could have put a link into:
# Windows PowerShell 5.1 follows a directory junction there and deletes its target.
# So recursive deletes below only ever run inside admin-only folders (after
# Lock-AdminDir has removed any link that was in them).
function Remove-Link($item) {
    if (-not (Test-ReparsePoint $item)) { return }
    if ($item.PSIsContainer) { cmd /c rmdir "$($item.FullName)" 2>&1 | Out-Null } else { cmd /c del /f /q "$($item.FullName)" 2>&1 | Out-Null }
}

# True when no principal other than SYSTEM / Administrators / TrustedInstaller can
# change $path: it owns nothing and holds no write-type Allow ACE on it. Deny ACEs
# are ignored (conservative). Inherit-only ACEs don't apply to the object itself.
function Test-PathAdminOnly([string]$path, [int64]$mask = $WriteMask) {
    try {
        $acl = Get-Acl -LiteralPath $path -ErrorAction Stop
        $owner = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
        if ($TrustedSids -notcontains $owner) { return $false }
        foreach ($r in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
            if ($r.AccessControlType -ne 'Allow') { continue }
            if ($r.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
            if ($TrustedSids -contains $r.IdentityReference.Value) { continue }
            if (([int64]$r.FileSystemRights) -band $mask) { return $false }
        }
        return $true
    } catch { return $false }
}

# An exe SYSTEM may run: the file and its folder admin-only (nobody else can swap the
# exe or plant a DLL beside it), and nobody else can delete-and-replace the folder
# through its parent.
function Test-ExeAdminOnly([string]$exe) {
    if (-not $exe -or -not (Test-Path -LiteralPath $exe -PathType Leaf)) { return $false }
    $dir = Split-Path -Parent $exe
    if (-not (Test-PathAdminOnly $exe) -or -not (Test-PathAdminOnly $dir)) { return $false }
    $parent = Split-Path -Parent $dir
    if ($parent -and -not (Test-PathAdminOnly $parent ([int64](0x40 -bor 0x10000000 -bor 0x40000000)))) { return $false }
    return $true
}

# Give $path exactly: SYSTEM + Administrators full control, Users read/execute, no
# inheritance, owned by Administrators. Any other explicit Allow ACE (an old grant
# to the node's user, say) is removed.
function Set-AdminOnlyAcl([string]$path, [switch]$Dir) {
    $inh = if ($Dir) { '(OI)(CI)' } else { '' }
    icacls $path /inheritance:r /grant:r "*S-1-5-18:${inh}(F)" "*S-1-5-32-544:${inh}(F)" "*S-1-5-32-545:${inh}(RX)" 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { return $false }
    try {
        foreach ($r in (Get-Acl -LiteralPath $path).GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])) {
            $sid = $r.IdentityReference.Value
            if ($r.AccessControlType -eq 'Allow' -and @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-32-545') -notcontains $sid) {
                icacls $path /remove:g "*$sid" 2>&1 | Out-Null
            }
        }
    } catch {}
    icacls $path /setowner '*S-1-5-32-544' 2>&1 | Out-Null
    return ($LASTEXITCODE -eq 0)
}

function Lock-AdminFile([string]$file) {
    if (-not (Test-Admin)) { return }
    $it = Get-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue
    if (-not $it -or $it.PSIsContainer -or (Test-ReparsePoint $it)) { return }
    if ((Test-PathAdminOnly $file) -and (Get-Acl -LiteralPath $file).AreAccessRulesProtected) { return }
    if (-not (Set-AdminOnlyAcl $file)) { Log "  (could not lock $file to administrators)" 'WARN' }
}

# Make $dir an admin-only folder (created if missing). A folder that is not admin-only
# yet may have been prepared by someone else: a junction in its place is removed (as
# a link), and once it is locked, links inside it are removed and everything in it
# takes the locked folder's permissions and owner. $true when it is admin-only.
function Lock-AdminDir([string]$dir) {
    if (-not (Test-Admin)) { return $false }
    try {
        $it = Get-Item -LiteralPath $dir -Force -ErrorAction SilentlyContinue
        if ($it -and (Test-ReparsePoint $it)) { Remove-Link $it; $it = $null }
        elseif ($it -and -not $it.PSIsContainer) { Remove-Item -LiteralPath $dir -Force; $it = $null }
        elseif ($it -and (Test-PathAdminOnly $dir) -and (Get-Acl -LiteralPath $dir).AreAccessRulesProtected) { return $true }
        if (-not $it) {
            # Whatever was there must be gone: icacls on a link would change the ACL of
            # whatever it points at.
            if (Test-Path -LiteralPath $dir) { Log "  (could not remove the link at $dir - not locking through it)" 'WARN'; return $false }
            New-Item -ItemType Directory -Path $dir | Out-Null
            if (Test-ReparsePoint (Get-Item -LiteralPath $dir -Force)) { Log "  ($dir became a link while it was being created - not locking it)" 'WARN'; return $false }
        }
        if (-not (Set-AdminOnlyAcl $dir -Dir)) { Log "  (could not lock $dir - icacls failed)" 'WARN'; return $false }
        $it = Get-Item -LiteralPath $dir -Force
        if ((Test-ReparsePoint $it) -or -not (Test-PathAdminOnly $dir)) { Log "  ($dir is not admin-only after locking it)" 'WARN'; return $false }
        Reset-TreeSafe $dir
        Log "  locked $dir to SYSTEM and Administrators (others read-only)" 'OK'
        return $true
    } catch { Log "  (could not lock ${dir}: $($_.Exception.Message))" 'WARN'; return $false }
}
# Walks the tree itself (never following a link) rather than icacls /T.
function Reset-TreeSafe([string]$dir) {
    foreach ($c in @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) {
        if (Test-ReparsePoint $c) { Remove-Link $c; continue }
        icacls $c.FullName /reset 2>&1 | Out-Null
        icacls $c.FullName /setowner '*S-1-5-32-544' 2>&1 | Out-Null
        if ($c.PSIsContainer) { Reset-TreeSafe $c.FullName }
    }
}

# Put a TRUSTED file ($src: verified, or this running script) at $dest with an
# admin-only ACL, with no moment where another account can open the new file for
# writing: it is staged in the locked tmp folder and renamed into place (same volume,
# so the rename keeps the locked ACL), then given its own explicit ACL. A link
# squatting on $dest is removed first; a folder there is an error. Not elevated: a
# plain copy.
function Install-LockedFile([string]$src, [string]$dest) {
    if (-not (Test-Admin) -or -not (Test-Path -LiteralPath $SysTmp)) { Copy-Item -LiteralPath $src -Destination $dest -Force; return }
    $d = Get-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue
    if ($d -and (Test-ReparsePoint $d)) { Remove-Link $d }
    elseif ($d -and $d.PSIsContainer) { throw "$dest is a folder, not a file - remove it and run again" }
    $stage = Join-Path $SysTmp ('stage-' + [guid]::NewGuid().ToString('N'))
    Copy-Item -LiteralPath $src -Destination $stage -Force
    try {
        $moved = $false
        for ($i = 1; $i -le 5 -and -not $moved; $i++) {
            try { Move-Item -LiteralPath $stage -Destination $dest -Force -ErrorAction Stop; $moved = $true }
            catch { if ($i -eq 5) { throw }; Start-Sleep -Seconds 2 }   # an exe may still be releasing its lock
        }
        Lock-AdminFile $dest
    } finally { Remove-Item -LiteralPath $stage -Force -ErrorAction SilentlyContinue }
}

# The locked folder for this script and the downloads. Elevated: fails closed - a
# download folder another account could write to is exactly what this prevents.
function Initialize-Tmp {
    if ($Tmp -ne $SysTmp) { Ensure-Dir $Tmp; return }
    if (-not (Lock-AdminDir $SysDir)) { throw "could not make $SysDir admin-only - not downloading anything into it." }
    Ensure-Dir $SysTmp
}

# DigiByte's install folder: the program files are admin-only (the maintenance task
# runs digibyted.exe from it as SYSTEM, and the DigiByte installer it launches writes
# into it); the node's user keeps Modify on what DigiByte-Qt writes - the data folder
# and wallet-backups (backupwallet runs inside DigiByte-Qt, as the user).
# digibyte.conf keeps its own ACL (Protect-SecretFile). The user's grant on the data
# folders is added BEFORE the folder above stops passing it down, so a running
# DigiByte-Qt never loses write access to its blocks for a moment.
function Protect-DigiByteDir {
    if (-not (Test-Admin) -or -not (Test-Path $DigiByteDir)) { return }
    if (Test-ReparsePoint (Get-Item -LiteralPath $DigiByteDir -Force)) { Log "  ($DigiByteDir is a link - its permissions are left alone)" 'WARN'; return }
    try {
        if ((Test-PathAdminOnly $DigiByteDir) -and (Get-Acl -LiteralPath $DigiByteDir).AreAccessRulesProtected) { return }
        $owners = @(Get-NodeOwnerSids | Where-Object { $_ -and $_ -ne 'S-1-5-18' })
        if ($owners.Count -eq 0) {
            Log "  (left permissions on $DigiByteDir as they are: could not tell which account runs the node)" 'WARN'
            return
        }
        $rw = @((Join-Path $DigiByteDir 'Data'), (Join-Path $DigiByteDir 'wallet-backups'))
        if ($DgbData -and $DgbData.StartsWith($DigiByteDir.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) { $rw += $DgbData }
        $grant = @(); foreach ($sid in $owners) { $grant += "*${sid}:(OI)(CI)(M)" }
        foreach ($d in @($rw | Select-Object -Unique)) {
            Ensure-Dir $d
            icacls $d /grant @grant 2>&1 | Out-Null
            if ($LASTEXITCODE -ne 0) { Log "  (could not grant the node's user access to $d - leaving $DigiByteDir as it is)" 'WARN'; return }
        }
        if (Set-AdminOnlyAcl $DigiByteDir -Dir) {
            Log "  locked $DigiByteDir program files to SYSTEM and Administrators; the node's user keeps Modify on its data and wallet-backups folders" 'OK'
        } else { Log "  (could not lock $DigiByteDir - icacls failed)" 'WARN' }
    } catch { Log "  (could not lock ${DigiByteDir}: $($_.Exception.Message))" 'WARN' }
}

# Files in the node folder that SYSTEM or an administrator runs or trusts.
function Protect-SystemFiles {
    if (-not (Test-Admin) -or -not (Test-Path $DigiAssetDir)) { return }
    [void](Lock-AdminDir (Split-Path -Parent $StateFile))
    $web = Join-Path $DigiAssetDir 'web'
    if (Test-Path -LiteralPath $web) { [void](Lock-AdminDir $web) }
    $files = @($NodeExe, (Join-Path $DigiAssetDir 'DigiAssetWindows-cli.exe'), $PoolExe, $InstalledScript, $InstalledTagFile) +
             @($NodeTools | ForEach-Object { Join-Path $DigiAssetDir $_ })
    foreach ($f in $files) { if (Test-Path -LiteralPath $f) { Lock-AdminFile $f } }
    # The log folder stays writable by the node's user (the logon launcher logs
    # there) - but never a junction that would aim SYSTEM's log writes elsewhere.
    $l = Get-Item -LiteralPath $LogDir -Force -ErrorAction SilentlyContinue
    if ($l -and (Test-ReparsePoint $l)) { Remove-Link $l; Ensure-Dir $LogDir; Log "  $LogDir was a link - replaced with a folder" 'WARN' }
}

# Both install folders, the locked maintenance folder, and the trusted files.
function Protect-InstallDirs {
    Protect-InstallDir $DigiAssetDir
    Initialize-Tmp
    Protect-DigiByteDir
    Protect-SystemFiles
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
    return @($sids | Where-Object { $_ -like 'S-1-5-21-*' -or $_ -like 'S-1-12-1-*' } | Select-Object -Unique)   # local/domain, or Entra ID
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

# A DigiAsset for Windows release tag, v<semver>-win.<N> (v0.3.3-win.155), as
# @{ Semver; Win }, or $null for anything else.
function ConvertTo-ReleaseTag($tag) {
    if ("$tag".Trim() -match '^v?(\d+(?:\.\d+){1,3})-win\.(\d+)$') {
        return [pscustomobject]@{ Semver = [version]$Matches[1]; Win = [int]$Matches[2] }
    }
    return $null
}
# -1 / 0 / 1 comparing two release tags (semver first, then the win build), or $null
# when either is not a release tag.
function Compare-ReleaseTag($a, $b) {
    $x = ConvertTo-ReleaseTag $a; $y = ConvertTo-ReleaseTag $b
    if (-not $x -or -not $y) { return $null }
    if ($x.Semver -ne $y.Semver) { return [Math]::Sign($x.Semver.CompareTo($y.Semver)) }
    return [Math]::Sign($x.Win.CompareTo($y.Win))
}
# The newer of two release tags; a release tag beats anything that isn't one.
function Get-NewerTag($a, $b) {
    $c = Compare-ReleaseTag $a $b
    if ($null -ne $c) { if ($c -ge 0) { return "$a".Trim() } else { return "$b".Trim() } }
    if (ConvertTo-ReleaseTag $a) { return "$a".Trim() }
    if (ConvertTo-ReleaseTag $b) { return "$b".Trim() }
    if ("$a".Trim()) { return "$a".Trim() }
    return "$b".Trim()
}

# Is $latest strictly newer than $current? DigiAsset release tags compare as
# release tags (0.3.3-win.155 is not a [version]); other versions numerically.
# A release tag over an unknown/unparseable installed value counts as newer. Two
# strings that are neither stay "different means update" - but never for a
# DigiAsset release, whose tag must parse (Get-ReleaseChecksums refuses one that
# doesn't), so a garbage tag can't drive a rollback.
function Test-Newer($latest, $current) {
    if ([string]::IsNullOrWhiteSpace($latest))  { return $false }
    if ([string]::IsNullOrWhiteSpace($current)) { return $true }
    $rc = Compare-ReleaseTag $latest $current
    if ($null -ne $rc) { return ($rc -gt 0) }
    if (ConvertTo-ReleaseTag $latest) { return $true }
    if (ConvertTo-ReleaseTag $current) { return $false }
    $l = $latest.TrimStart('v'); $c = $current.TrimStart('v')
    try { return ([version]$l -gt [version]$c) } catch { return ($l -ne $c) }
}

function Read-State {
    # Always return an object with all fields present, so Service mode can
    # assign to them even if an older/partial state file is on disk (assigning
    # to a missing property of a PSCustomObject throws in PowerShell 5.1).
    $d = @{ digibyte = ''; kubo = ''; digiasset = ''; script = ''; user = ''; startOnLogon = ''; dgbData = ''; ipfsMode = '' }
    if (Test-Path $StateFile) {
        try {
            $j = Get-Content $StateFile -Raw | ConvertFrom-Json
            foreach ($k in @('digibyte','kubo','digiasset','script','user','startOnLogon','dgbData','ipfsMode')) {
                if (($j.PSObject.Properties.Name -contains $k) -and $j.$k) { $d[$k] = [string]$j.$k }
            }
        } catch {}
    }
    return [pscustomobject]$d
}
function Write-State($state) {
    Ensure-Dir (Split-Path -Parent $StateFile)
    ($state | ConvertTo-Json) | Set-Content -Path $StateFile -Encoding UTF8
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

# --- Internet-facing ports ---------------------------------------------------
# IPFS swarm (default 4001, TCP+UDP: what the pool verifies) and DigiByte P2P
# (default 12024, TCP). -Mode SetPorts changes them, e.g. for two nodes behind one
# router, and records them in config.cfg as ipfsswarmport / digibyteport - where the
# firewall rules, the UPnP forward, the port test and the node itself read them.
function Get-NodePorts {
    $c = Read-Conf $NodeConfig
    $p = @{ ipfs = 4001; dgb = 12024 }
    foreach ($k in @(@('ipfs', 'ipfsswarmport'), @('dgb', 'digibyteport'))) {
        $v = 0
        if ([int]::TryParse("$($c[$k[1]])", [ref]$v) -and $v -ge 1 -and $v -le 65535) { $p[$k[0]] = $v }
    }
    return $p
}

function Get-IpfsApi {
    $api = 'http://127.0.0.1:5001/api/v0/'
    $cfg = Read-Conf $NodeConfig
    if ($cfg['ipfspath']) { $api = $cfg['ipfspath']; if (-not $api.EndsWith('/')) { $api += '/' } }
    # "localhost" makes Windows PowerShell try IPv6 ::1 first, and IPFS listens on 127.0.0.1
    # only: every call paid ~2.5s for the refused attempt, enough to time out a busy node.
    return ($api -replace '//localhost:', '//127.0.0.1:')
}

# Set key=value in a key=value file (config.cfg, digibyte.conf), keeping its comments
# and its permissions. Only top-level lines count: in digibyte.conf a [test] or
# [regtest] section has its own port=, which must not be touched. Returns $true when
# the file changed.
function Set-ConfKey([string]$path, [string]$key, [string]$value) {
    $out = New-Object System.Collections.Generic.List[string]
    $hit = $false; $changed = $false; $inSection = $false; $added = $false
    foreach ($l in @(Get-Content $path)) {
        if ($l -match '^\s*\[') {
            if (-not $hit -and -not $added) { $out.Add("$key=$value"); $added = $true; $changed = $true }
            $inSection = $true
        }
        if (-not $inSection -and $l -match ('^\s*' + [regex]::Escape($key) + '\s*=(.*)$')) {
            if ($hit) { $changed = $true; continue }   # a duplicate: DigiByte would take the first, drop the rest
            $hit = $true
            if ($Matches[1].Trim() -ne $value) { $l = "$key=$value"; $changed = $true }
        }
        $out.Add($l)
    }
    if (-not $hit -and -not $added) { $out.Add("$key=$value"); $changed = $true }
    if ($changed) { Set-Content -Path $path -Value $out -Encoding ASCII }   # rewrites the same file, so its ACL stays
    return $changed
}

function Stop-IpfsDesktop {
    # Someone else's kubo (Find-ExternalKubo): never shut down or killed from here.
    if (Test-ExternalKuboMode) { Log '  restart your IPFS daemon to apply the new IPFS settings (it is not IPFS Desktop, so setup leaves it running).' 'WARN'; return }
    try { Invoke-RestMethod -Uri ((Get-IpfsApi) + 'shutdown') -Method Post -TimeoutSec 10 | Out-Null } catch {}
    for ($i = 0; $i -lt 60 -and (Test-ProcRunning 'ipfs'); $i++) { Start-Sleep -Seconds 1 }
    Get-Process 'IPFS Desktop', 'ipfs' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    for ($i = 0; $i -lt 15 -and ((Test-ProcRunning 'IPFS Desktop') -or (Test-ProcRunning 'ipfs')); $i++) { Start-Sleep -Seconds 1 }
}

# Remove this PC's UPnP mappings for the given ports (only ones pointing at us - on a
# shared router the other node may hold the same external port).
function Remove-UpnpForward($maps) {
    $ip = Get-LocalIPv4
    try {
        $col = (New-Object -ComObject HNetCfg.NATUPnP).StaticPortMappingCollection
        if ($null -eq $col) { return }
        foreach ($m in $maps) {
            try {
                $cur = $col.Item($m.port, $m.proto)
                if ($cur -and $cur.InternalClient -eq $ip) { $col.Remove($m.port, $m.proto); Log ("  UPnP: removed old {0} {1}" -f $m.proto, $m.port) }
            } catch {}
        }
    } catch {}
}

# Change the IPFS swarm and/or DigiByte P2P port everywhere it lives: IPFS's own config
# (Swarm, plus Announce/AppendAnnounce if [F] set them), digibyte.conf, config.cfg, the
# firewall and UPnP - then restart what has to read it (IPFS, DigiByte, the node).
# 0 = leave that port alone.
function Set-NodePorts([int]$NewIpfs = 0, [int]$NewDgb = 0) {
    $cur = Get-NodePorts
    $dgbCfg = Read-Conf $DgbConf
    $taken = @{ 5001 = 'the IPFS API'; 8080 = 'the IPFS gateway'; 8090 = 'the web console'; $RpcPort = 'DigiByte RPC'; 14024 = 'the node RPC' }
    if ($dgbCfg['rpcport']) { try { $taken[[int]$dgbCfg['rpcport']] = 'DigiByte RPC' } catch {} }
    foreach ($n in @($NewIpfs, $NewDgb) | Where-Object { $_ }) {
        if ($n -lt 1024 -or $n -gt 65535) { throw "Port $n is out of range - use 1024 to 65535." }
        if ($taken.ContainsKey($n)) { throw "Port $n is already used by $($taken[$n]) - pick another." }
    }
    if ($NewIpfs -and $NewDgb -and $NewIpfs -eq $NewDgb) { throw 'The IPFS and DigiByte ports must differ.' }
    $oldDgb = 12024; if ($dgbCfg['port']) { try { $oldDgb = [int]$dgbCfg['port'] } catch {} }
    $ipfsChanged = $false; $dgbChanged = $false; $oldIpfs = $cur.ipfs

    if ($NewIpfs) {
        if (-not (Wait-ForIpfs 120)) { throw "IPFS is not answering ($(Get-IpfsDownReason)), and its port can only be changed while it is. Start IPFS Desktop, wait a minute, then run this again." }
        $api = Get-IpfsApi
        $swarm = @((Invoke-RestMethod -Uri ($api + 'config?arg=Addresses.Swarm') -Method Post -TimeoutSec 15).Value)
        $m = $swarm | ForEach-Object { if ("$_" -match '/tcp/(\d+)') { [int]$Matches[1] } } | Select-Object -First 1
        if ($m) { $oldIpfs = $m }
        if ($oldIpfs -ne $NewIpfs) {
            foreach ($key in 'Addresses.Swarm', 'Addresses.Announce', 'Addresses.AppendAnnounce') {
                $list = @((Invoke-RestMethod -Uri ($api + "config?arg=$key") -Method Post -TimeoutSec 15).Value | Where-Object { $_ })
                if ($list.Count -eq 0) { continue }
                $new = @($list | ForEach-Object { "$_" -replace ('/(tcp|udp)/' + $oldIpfs + '(?=/|$)'), ('/$1/' + $NewIpfs) })
                if (($new -join ' ') -eq ($list -join ' ')) { continue }
                $json = ConvertTo-Json -InputObject $new -Compress   # -InputObject keeps a 1-item list an array
                Invoke-RestMethod -Uri ($api + "config?arg=$key&arg=$([Uri]::EscapeDataString($json))&json=true") -Method Post -TimeoutSec 15 | Out-Null
                Log "  IPFS $key : port $oldIpfs -> $NewIpfs" 'OK'
            }
            $ipfsChanged = $true
        }
        Set-ConfKey $NodeConfig 'ipfsswarmport' "$NewIpfs" | Out-Null
    }
    if ($NewDgb) {
        if ($oldDgb -ne $NewDgb) {
            Set-ConfKey $DgbConf 'port' "$NewDgb" | Out-Null
            Log "  digibyte.conf: port $oldDgb -> $NewDgb" 'OK'
            $dgbChanged = $true
        }
        Set-ConfKey $NodeConfig 'digibyteport' "$NewDgb" | Out-Null
    }
    if (-not ($ipfsChanged -or $dgbChanged)) { Log '  ports already set - nothing to change.' 'OK'; return }

    # Firewall: drop the rules named for the old ports, open the new ones.
    $old = @()
    if ($ipfsChanged) { $old += "DigiStamp IPFS swarm (TCP $oldIpfs)", "DigiStamp IPFS swarm (UDP $oldIpfs)" }
    if ($dgbChanged)  { $old += "DigiByte P2P (TCP $oldDgb)" }
    foreach ($n in $old) { Remove-NetFirewallRule -DisplayName $n -ErrorAction SilentlyContinue }
    Ensure-Firewall
    if (-not $NoUpnp) {
        $gone = @()
        if ($ipfsChanged) { $gone += @{ port = $oldIpfs; proto = 'TCP' }, @{ port = $oldIpfs; proto = 'UDP' } }
        if ($dgbChanged)  { $gone += @{ port = $oldDgb; proto = 'TCP' } }
        Remove-UpnpForward $gone
        Invoke-UpnpForward | Out-Null
    }

    Restart-NodeServices $ipfsChanged $dgbChanged 'changing ports'
}

# --- Network footprint -----------------------------------------------------------
# A home router tracks every connection through it, and when its table fills it drops
# new ones - DNS and the pool first, so the internet seems to come and go every few
# minutes. Stock IPFS with its port forwarded becomes a full DHT server (hundreds of
# peers) and re-announces every block it holds, and DigiByte was allowed 400 peers.
# Hosting and pool verification need none of that:
#   IPFS      Routing.Type autoclient - a DHT client: it still finds content and
#             announces its own, and the pool dials it at the address it reports;
#             ConnMgr 32-64 peers; announce only the root of each pinned file
#             (the pool's coverage check looks up exactly those roots).
#   DigiByte  maxconnections 32 (it still makes its own 10 outbound connections) and
#             maxuploadtarget 5000 MB/day of old blocks served to syncing peers.
# Only defaults are changed (ours - 400/125 connections, unlimited upload - or no line
# at all, which means DigiByte's 125 / unlimited): a value the operator set is left alone. IPFS has to be
# running (its settings go through its API). Takes effect when IPFS / DigiByte next
# start. Returns @{ ipfs = changed; dgb = changed }.
function Set-NetworkFootprint {
    $res = @{ ipfs = $false; dgb = $false }
    if (Test-Path $DgbConf) {
        $dc = Read-Conf $DgbConf
        foreach ($k in @(@{ key = 'maxconnections';  old = @('', '400', '125'); new = '32' },
                         @{ key = 'maxuploadtarget'; old = @('', '0');          new = '5000' })) {
            $cur = "$($dc[$k.key])"
            if ($k.old -contains $cur -and (Set-ConfKey $DgbConf $k.key $k.new)) {
                $res.dgb = $true
                Log "  digibyte.conf: $($k.key) $(if ($cur) { $cur } else { '(default)' }) -> $($k.new)" 'OK'
            }
        }
    }
    if (-not (Test-IpfsUp) -and ((Test-ProcRunning 'IPFS Desktop') -or (Test-ProcRunning 'ipfs'))) {
        Log '  IPFS is open but not answering yet (it may still be starting) - waiting up to 2 minutes...'
        Wait-ForIpfs 120 | Out-Null
    }
    if (-not (Test-IpfsUp)) { Log "  IPFS connection settings not applied now - $(Get-IpfsDownReason). They are applied on a later run." 'WARN'; return $res }
    $api = Get-IpfsApi
    try {
        $ver = [version]'0.0'
        try { $v = (Invoke-RestMethod -Uri ($api + 'version') -Method Post -TimeoutSec 15).Version; $ver = [version](($v -split '-')[0]) } catch {}
        $cfg = Invoke-RestMethod -Uri ($api + 'config/show') -Method Post -TimeoutSec 15
        $set = {
            param($key, $value, [switch]$Json)
            $u = $api + "config?arg=$key&arg=$([Uri]::EscapeDataString("$value"))"
            if ($Json) { $u += '&json=true' }
            Invoke-RestMethod -Uri $u -Method Post -TimeoutSec 15 | Out-Null
            Log "  IPFS $key = $value" 'OK'
            $res.ipfs = $true
        }
        # autoclient arrived in kubo 0.21; an unknown value would stop the daemon starting
        $rt = "$($cfg.Routing.Type)"
        if ($ver -ge [version]'0.21' -and ($rt -eq '' -or $rt -eq 'auto')) { & $set 'Routing.Type' 'autoclient' }
        $cm = $cfg.Swarm.ConnMgr
        if ("$($cm.Type)" -ne 'none' -and $null -eq $cm.HighWater) {
            & $set 'Swarm.ConnMgr.LowWater' 32 -Json
            & $set 'Swarm.ConnMgr.HighWater' 64 -Json
        }
        # kubo 0.38 moved Reprovider.Strategy to Provide.Strategy (and migrates the file)
        $key = if ($cfg.PSObject.Properties['Provide']) { 'Provide.Strategy' } else { 'Reprovider.Strategy' }
        $cur = if ($key -eq 'Provide.Strategy') { "$($cfg.Provide.Strategy)" } else { "$($cfg.Reprovider.Strategy)" }
        if ($cur -eq '' -or $cur -eq 'all') { & $set $key 'roots' }
    } catch { Log "  (could not update the IPFS connection settings: $($_.Exception.Message))" 'WARN' }
    return $res
}

# Restart IPFS and/or DigiByte, and the node that needs both, so they read changed
# settings. The supervisor is paused meanwhile so it doesn't restart things half way;
# it brings everything back once the pause is cleared.
function Restart-NodeServices([bool]$ipfs, [bool]$dgb, [string]$why) {
    if (-not ($ipfs -or $dgb)) { return }
    Log '  restarting the node, then IPFS / DigiByte, so they use the new settings...' 'STEP'
    Set-SupervisorPause $why
    try {
        Stop-NodeGracefully
        if ($ipfs) { Stop-IpfsDesktop }
        if ($dgb)  { Stop-DigiByteGracefully }
    } catch { Clear-SupervisorPause; throw }
    Confirm-NodeStack | Out-Null   # starts them again and clears the pause
}

# Make sure DigiByte, IPFS Desktop and the node are all running before a mode finishes,
# and say so. DigiByte can take many minutes to start - it loads and checks its block
# index (some 25 million blocks) before RPC answers, longer on an old PC or a hard disk
# - so its progress is shown instead of the window looking hung, and each step is
# logged with the time it took. The supervisor is paused meanwhile so it can't start a
# second copy of anything. Returns $true when all three are up.
function Confirm-NodeStack([int]$dgbWaitMin = 30) {
    Log '  making sure DigiByte, IPFS and the node are running...' 'STEP'
    Set-SupervisorPause 'starting DigiByte, IPFS and the node'
    try {
        if (-not (Test-ProcRunning 'digibyte-qt') -and -not (Test-ProcRunning 'digibyted')) { Log '  starting DigiByte...'; Start-DigiByteWallet | Out-Null }
        if (-not (Test-ProcRunning 'IPFS Desktop')) { Log '  starting IPFS Desktop...'; Start-IpfsDesktop | Out-Null }
        if (-not (Wait-ForIpfs 300)) { Log '  IPFS did not answer within 5 minutes.' 'WARN' }

        $t0 = Get-Date; $stepStart = $t0; $last = ''; $restarted = $false; $nextNote = 2
        $state = Get-DigiByteState
        while ($state -ne 'ready' -and ((Get-Date) - $t0).TotalMinutes -lt $dgbWaitMin) {
            if ($state -eq 'not running' -and -not $restarted) {   # closed, or it stopped while starting
                Log '  DigiByte is not running - starting it.' 'WARN'; Start-DigiByteWallet | Out-Null; $restarted = $true
            }
            if ($state -ne $last) {
                if ($last) { Log ("    ({0} took {1:N0}s)" -f $last, ((Get-Date) - $stepStart).TotalSeconds) }
                Log "  DigiByte is starting: $state"; $last = $state; $stepStart = Get-Date
            }
            $mins = ((Get-Date) - $t0).TotalMinutes
            if ($mins -ge $nextNote) { Log ("  ...still starting ({0:N0} min so far: {1}). This is normal on a large chain or an older PC." -f $mins, $state); $nextNote += 2 }
            Start-Sleep -Seconds 5
            $state = Get-DigiByteState
        }
        if ($last) { Log ("    ({0} took {1:N0}s)" -f $last, ((Get-Date) - $stepStart).TotalSeconds) }
        if ($state -eq 'ready') {
            if ($last) { Log ("  DigiByte is ready (start-up took {0:N0} min)." -f ((Get-Date) - $t0).TotalMinutes) 'OK' }
        } else {
            Log "  DigiByte still not ready after $dgbWaitMin min ($state) - starting the node anyway; it waits for DigiByte." 'WARN'
        }

        if (-not (Test-ProcRunning 'DigiAssetWindows')) {
            Log '  starting the DigiAsset node...'
            Start-Node | Out-Null
            Start-Sleep -Seconds 10   # long enough to see it didn't exit straight away
        }
    } finally { Clear-SupervisorPause }

    $dgbState = Get-DigiByteState; $ipfsUp = Test-IpfsUp; $nodeUp = Test-ProcRunning 'DigiAssetWindows'
    Log ("  DigiByte: {0}   IPFS: {1}   DigiAsset node: {2}" -f $dgbState, $(if ($ipfsUp) { 'running' } else { 'NOT answering' }), $(if ($nodeUp) { 'running' } else { 'NOT running' })) $(if ($dgbState -eq 'ready' -and $ipfsUp -and $nodeUp) { 'OK' } else { 'WARN' })
    if (-not $nodeUp) { Log "  The node is not running - open it from Start > DigiAsset for Windows; its window shows why it stopped." 'WARN' }
    if (-not $ipfsUp) { Log "  IPFS is not answering - $(Get-IpfsDownReason)." 'WARN' }
    if ($dgbState -eq 'not running') { Log '  DigiByte is not running - open DigiByte Core from Start > DigiAsset for Windows.' 'WARN' }
    return ($dgbState -eq 'ready' -and $ipfsUp -and $nodeUp)
}

# --- Start-menu folder + taskbar pins -----------------------------------------
# The three apps in Start > DigiAsset for Windows, and pinned to the taskbar on
# Windows 11. Windows has no API to pin; the supported way is a taskbar layout file
# set as the "Start Layout" policy. On Windows 10 the same policy also locks the Start
# menu, so there only the Start-menu folder is made.
$AppFolder     = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\DigiAsset for Windows'
$TaskbarLayout = Join-Path $DigiAssetDir 'taskbar-layout.xml'

function Set-AppShortcuts {
    try {
        Ensure-Dir $AppFolder
        $shell = New-Object -ComObject WScript.Shell
        $apps = @(
            @{ name = 'DigiByte Core';         exe = (Get-DigiByteQt);    args = (Get-DgbQtArgs); dir = $DigiByteDir },
            @{ name = 'IPFS Desktop';          exe = (Get-IpfsDesktopExe); args = '';              dir = '' },
            @{ name = 'DigiAsset for Windows'; exe = $NodeExe;            args = '';              dir = $DigiAssetDir })
        $made = @()
        foreach ($a in $apps) {
            if (-not $a.exe -or -not (Test-Path $a.exe)) { continue }
            $path = Join-Path $AppFolder ($a.name + '.lnk')
            $lnk = $shell.CreateShortcut($path)
            $dir = if ($a.dir) { $a.dir } else { Split-Path -Parent $a.exe }
            if ($lnk.TargetPath -eq $a.exe -and $lnk.Arguments -eq $a.args -and $lnk.WorkingDirectory -eq $dir) { $made += $path; continue }
            $lnk.TargetPath = $a.exe; $lnk.Arguments = $a.args; $lnk.WorkingDirectory = $dir; $lnk.IconLocation = "$($a.exe),0"
            $lnk.Save()
            Log "  + Start menu: DigiAsset for Windows > $($a.name)" 'OK'
            $made += $path
        }
        return $made
    } catch { Log "  (could not create the Start-menu shortcuts: $($_.Exception.Message))" 'WARN'; return @() }
}

function Set-TaskbarPins($links) {
    try {
        $build = [Environment]::OSVersion.Version.Build
        if ($build -lt 22000) { Log '  taskbar: Windows 10 - not pinned (its pin policy would lock the Start menu). Pin them from Start > DigiAsset for Windows.'; return }
        if (-not $links -or @($links).Count -eq 0) { return }
        $pol = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\Explorer'
        $cur = (Get-ItemProperty $pol -Name StartLayoutFile -ErrorAction SilentlyContinue).StartLayoutFile
        if ($cur -and $cur -ne $TaskbarLayout) { Log "  taskbar: a Start layout policy is already set ($cur) - left alone, apps not pinned." 'WARN'; return }
        # PinGeneration lets a user unpin for good. Builds without it (before the June
        # 2025 update) ignore the WHOLE file when it's there, so it is added only where
        # supported; there an unpinned app comes back at the next sign-in.
        $ubr = 0; try { $ubr = [int](Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name UBR).UBR } catch {}
        $gen = ($build -ge 26200) -or ($build -eq 26100 -and $ubr -ge 4484) -or ($build -eq 22631 -and $ubr -ge 5549)
        $attr = if ($gen) { ' PinGeneration="1"' } else { '' }
        $pins = @($links | ForEach-Object { "        <taskbar:DesktopApp DesktopApplicationLinkPath=`"$([Security.SecurityElement]::Escape($_))`"$attr/>" })
        $xml = @(
            '<?xml version="1.0" encoding="utf-8"?>',
            '<!-- Written by DigiAsset for Windows (setup-digiasset.ps1): pins its apps to the taskbar. -->',
            '<LayoutModificationTemplate xmlns="http://schemas.microsoft.com/Start/2014/LayoutModification"',
            '    xmlns:defaultlayout="http://schemas.microsoft.com/Start/2014/FullDefaultLayout"',
            '    xmlns:start="http://schemas.microsoft.com/Start/2014/StartLayout"',
            '    xmlns:taskbar="http://schemas.microsoft.com/Start/2014/TaskbarLayout" Version="1">',
            '  <CustomTaskbarLayoutCollection>',
            '    <defaultlayout:TaskbarLayout>',
            '      <taskbar:TaskbarPinList>') + $pins + @(
            '      </taskbar:TaskbarPinList>',
            '    </defaultlayout:TaskbarLayout>',
            '  </CustomTaskbarLayoutCollection>',
            '</LayoutModificationTemplate>')
        $text = ($xml -join "`r`n") + "`r`n"
        # Rewrite only on a change: Windows re-applies the layout when the file is newer.
        $old = if (Test-Path $TaskbarLayout) { [IO.File]::ReadAllText($TaskbarLayout) } else { '' }
        if ($old -ne $text) { [IO.File]::WriteAllText($TaskbarLayout, $text, (New-Object System.Text.UTF8Encoding($false))) }
        if (-not (Test-Path $pol)) { New-Item $pol -Force | Out-Null }
        if ($cur -ne $TaskbarLayout -or $old -ne $text) {
            New-ItemProperty $pol -Name StartLayoutFile -Value $TaskbarLayout -PropertyType ExpandString -Force | Out-Null
            New-ItemProperty $pol -Name LockedStartLayout -Value 1 -PropertyType DWord -Force | Out-Null
            Log "  taskbar: $(@($links).Count) app(s) pinned via policy - they appear at the next sign-in (at once on the newest Windows 11)." 'OK'
        }
    } catch { Log "  (could not pin the apps to the taskbar: $($_.Exception.Message))" 'WARN' }
}

function Set-AppPins { Set-TaskbarPins (Set-AppShortcuts) }

function Test-IpfsPortOpen {
    try { return ((Invoke-RestMethod "https://ifconfig.co/port/$((Get-NodePorts).ipfs)" -TimeoutSec 15).reachable -eq $true) }
    catch { return $null }   # $null = couldn't run the test (don't treat as closed)
}

# The pool publishes its treasury (donation) address + balance at
# <pool>/pool/stats.json. Returns the parsed object, or $null if unreachable.
function Get-TreasuryInfo {
    try { return (Invoke-RestMethod -Uri "$($PoolServer.TrimEnd('/'))/pool/stats.json" -TimeoutSec 15) }
    catch { return $null }
}

# This PC's primary LAN IPv4 - the address the user points their router's port
# forward / NAT rules AT. Returns $null if it can't be determined.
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
    try {
        $v4 = [System.Net.Dns]::GetHostAddresses([System.Net.Dns]::GetHostName()) |
              Where-Object { $_.AddressFamily -eq 'InterNetwork' -and $_.ToString() -notlike '127.*' -and $_.ToString() -notlike '169.254.*' } |
              Select-Object -First 1
        if ($v4) { return $v4.ToString() }
    } catch {}
    return $null
}

# ---------------------------------------------------------------------------
#  Scheduled tasks (idempotent)
# ---------------------------------------------------------------------------
# NOTE: Register-DaemonTask + Register-DigiByteTask were removed here. They created
# the SYSTEM-level headless DigiByte task ($TaskDigiByte), which this script now
# UNREGISTERS on upgrade in favour of the GUI wallet started by a logon task - so
# they were not merely uncalled, they built the thing the install tears down. The
# node/pool daemons use Register-GuardedLogonTask + the maintenance task instead.

# Visible logon task that only starts the node if it isn't already running
# (so a manual start + the logon task can't produce two windows).
function Register-GuardedLogonTask($name, $exe, $workdir, $procName, $arguments = '', $user = '') {
    $argPart = ''
    if ($arguments) { $argPart = " -ArgumentList '$arguments'" }   # arg must be space-free (no quotes)
    $guard = "if (-not (Get-Process '$procName' -ErrorAction SilentlyContinue)) { Start-Process -FilePath '$exe' -WorkingDirectory '$workdir'$argPart }"
    $a = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-WindowStyle Hidden -ExecutionPolicy Bypass -Command `"$guard`""
    $t = New-ScheduledTaskTrigger -AtLogOn
    $u = if ($user) { $user } else { [Security.Principal.WindowsIdentity]::GetCurrent().Name }
    $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero)
    Register-ScheduledTask -TaskName $name -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null
}

# The copy of this script the tasks run: the admin-only one in maintenance\ once it
# exists, else (an install that could not stage it) the handy copy.
function Get-TaskScript { if (Test-Path -LiteralPath $SysScript) { return $SysScript } else { return $InstalledScript } }

# Tasks registered before 2.46 run the copy in the node folder, which the node's
# user can change - and the maintenance task runs it as SYSTEM. Point them at the
# admin-only copy (only the -File path changes; triggers and principal stay).
function Repair-TaskScriptPaths {
    if (-not (Test-Path -LiteralPath $SysScript) -or -not (Test-PathAdminOnly $SysScript)) { return }
    foreach ($name in @($TaskMaint, $TaskNode)) {
        $t = Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $t) { continue }
        $acts = @($t.Actions); $hit = $false
        foreach ($a in $acts) {
            if ("$($a.Arguments)" -match '-File\s+"([^"]*setup-digiasset\.ps1)"' -and $Matches[1] -ne $SysScript) {
                $a.Arguments = $a.Arguments.Replace($Matches[1], $SysScript); $hit = $true
            }
        }
        if (-not $hit) { continue }
        try { Set-ScheduledTask -TaskName $t.TaskName -TaskPath $t.TaskPath -Action $acts -ErrorAction Stop | Out-Null; Log "  task '$name' now runs $SysScript (admin-only copy)." 'OK' }
        catch { Log "  (could not point task '$name' at ${SysScript}: $($_.Exception.Message))" 'WARN' }
    }
}

# The node's logon task runs THIS script in -Mode LaunchNode, which waits for
# IPFS + DigiByte to be ready and then (re)starts the node - so the node never
# races its dependencies at login.
function Register-NodeLaunchTask($user = '') {
    $arg = "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$(Get-TaskScript)`" -Mode LaunchNode -DigiByteDir `"$DigiByteDir`" -DigiAssetDir `"$DigiAssetDir`""
    $a = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $arg
    $t = New-ScheduledTaskTrigger -AtLogOn
    $u = if ($user) { $user } else { [Security.Principal.WindowsIdentity]::GetCurrent().Name }
    $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero)
    Register-ScheduledTask -TaskName $TaskNode -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null
}

# Maintenance task: runs THIS script in -Mode Service at boot, and again every
# 6 hours so issues are caught even without a reboot.
function Register-MaintenanceTask {
    $arg = "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$(Get-TaskScript)`" -Mode Service -DigiByteDir `"$DigiByteDir`" -DigiAssetDir `"$DigiAssetDir`" -PoolServer `"$PoolServer`""
    $a = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $arg
    $tStart = New-ScheduledTaskTrigger -AtStartup
    try { $tStart.Delay = 'PT2M' } catch {}   # let the daemons come up first (best-effort)
    $tEvery = New-ScheduledTaskTrigger -Once -At ((Get-Date).AddMinutes(10)) `
                -RepetitionInterval (New-TimeSpan -Hours 6) -RepetitionDuration (New-TimeSpan -Days 3650)
    $p = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
            -ExecutionTimeLimit (New-TimeSpan -Hours 2)
    Register-ScheduledTask -TaskName $TaskMaint -Action $a -Trigger $tStart,$tEvery -Principal $p -Settings $s -Force | Out-Null
}

# --- Auto-login (Autologon) ---------------------------------------------------
# DigiByte-Qt, IPFS Desktop and the node are desktop apps started by LOGON tasks,
# so after a reboot (Windows Update does this unattended) nothing runs until
# someone logs in. Windows auto-login closes that gap. Sysinternals Autologon is
# the supported way to turn it on: it stores the password as an encrypted LSA
# secret, where setting DefaultPassword by hand would leave it in plain text in
# the registry - so this script only CHECKS the registry and never writes it.
$WinlogonKey = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
$AutologonUrl = 'https://live.sysinternals.com/Autologon64.exe'

# Returns @{ Enabled; User; Problem }. Enabled only when it will actually log the
# node's user in: AutoAdminLogon=1, a user name, no AutoLogonCount about to run
# out, and (if known) the same account the logon tasks belong to.
function Get-AutologonStatus($expectedUser = '') {
    $w = $null
    try { $w = Get-ItemProperty -Path $WinlogonKey -ErrorAction Stop } catch {}
    $on = $w -and ("$($w.AutoAdminLogon)" -eq '1')
    $user = if ($w -and $w.DefaultUserName) {
        if ($w.DefaultDomainName -and "$($w.DefaultUserName)" -notmatch '[\\@]') { "$($w.DefaultDomainName)\$($w.DefaultUserName)" } else { "$($w.DefaultUserName)" }
    } else { '' }
    $problem = ''
    if (-not $on) {
        $problem = 'Windows auto-login is OFF - after a reboot nothing starts until someone logs in.'
        # Windows 11 "only allow Windows Hello sign-in" hides/blocks password auto-login.
        try {
            $pl = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\PasswordLess\Device' -ErrorAction Stop
            if ("$($pl.DevicePasswordLessBuildVersion)" -eq '2') {
                $problem += ' Turn OFF "For improved security, only allow Windows Hello sign-in" (Settings > Accounts > Sign-in options) first, or auto-login cannot work.'
            }
        } catch {}
    } elseif (-not $user) {
        $problem = 'auto-login is on but no user name is set (DefaultUserName) - it will not log anyone in.'
    } elseif ($w.PSObject.Properties.Name -contains 'AutoLogonCount') {
        $problem = "auto-login is limited to $($w.AutoLogonCount) more logon(s) (AutoLogonCount) and then turns itself off. Re-run Autologon to make it permanent."
    } elseif ($expectedUser) {
        # Compare the bare account names - DOMAIN\user vs user vs MicrosoftAccount\email.
        $bare = { param($s) ("$s" -split '\\')[-1].ToLower() }
        if ((& $bare $user) -ne (& $bare $expectedUser)) {
            $problem = "auto-login signs in '$user', but the node's start-up tasks belong to '$expectedUser' - nothing would start. Set Autologon to '$expectedUser'."
        }
    }
    return @{ Enabled = ($on -and $user -and -not $problem); User = $user; Problem = $problem }
}

# Download Sysinternals Autologon, refuse it unless it carries a valid Microsoft
# signature, then open it for the user (they type their own password into it).
# Returns $true if Autologon was launched and closed.
function Start-AutologonTool {
    $exe = Join-Path $Tmp 'Autologon64.exe'
    if (-not (Get-File $AutologonUrl $exe 2)) { Write-Host "   Could not download Autologon from $AutologonUrl" -ForegroundColor Yellow; return $false }
    $sig = Get-AuthenticodeSignature -FilePath $exe
    if ($sig.Status -ne 'Valid' -or "$($sig.SignerCertificate.Subject)" -notmatch 'O=Microsoft Corporation') {
        Remove-Item $exe -Force -ErrorAction SilentlyContinue
        Write-Host "   The downloaded Autologon is not validly signed by Microsoft ($($sig.Status)) - not running it." -ForegroundColor Red
        return $false
    }
    Write-Host '   Opening Autologon. Check the Username + Domain it shows are YOUR account,' -ForegroundColor White
    Write-Host '   type your Windows password, click ENABLE, then close it.' -ForegroundColor White
    Start-Process -FilePath $exe -ArgumentList '-accepteula' -Wait
    return $true
}

# Up-front install question: RECOMMEND auto-login and offer to open Autologon.
# Never blocks - ENTER opens it, anything else carries on. The closing summary,
# monitor-node.ps1 and every maintenance run keep reminding until it is on.
function Request-Autologon {
    if ($SkipAutologon) { return }
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    $st = Get-AutologonStatus $me
    if ($st.Enabled) { Write-Host "2) Auto-login: already on for $($st.User) - good." -ForegroundColor Green; return }
    Write-Host ''
    Write-Host '2) Windows auto-login (recommended for an always-on node)' -ForegroundColor White
    Write-Host '   The wallet, IPFS and the node start when you LOG IN. Windows Update reboots on its' -ForegroundColor Gray
    Write-Host '   own, and without auto-login the node then stays DOWN until someone signs in -' -ForegroundColor Gray
    Write-Host '   no hosting, no pool payouts. Microsoft''s free Sysinternals Autologon fixes that;' -ForegroundColor Gray
    Write-Host '   your password is stored encrypted by Windows, not by this script.' -ForegroundColor Gray
    Write-Host "   Now: $($st.Problem)" -ForegroundColor Yellow
    $a = "$(Read-Host '   Press ENTER to open Autologon now, or type N to do it later')".Trim()
    if ($a -match '^[Nn]') {
        Write-Host '   OK - you can set it up any time: https://learn.microsoft.com/sysinternals/downloads/autologon' -ForegroundColor Gray
        Log 'install: auto-login not set up (operator chose later).' 'WARN'
        return
    }
    if (Start-AutologonTool) {
        $st = Get-AutologonStatus $me
        if ($st.Enabled) { Write-Host "   Auto-login is ON for $($st.User)." -ForegroundColor Green; Log "install: auto-login enabled for $($st.User)." 'OK'; return }
        Write-Host "   Not on yet: $($st.Problem)" -ForegroundColor Yellow
    }
    Write-Host '   Set it up any time with Autologon: https://learn.microsoft.com/sysinternals/downloads/autologon' -ForegroundColor Gray
    Log "install: auto-login not configured ($($st.Problem))" 'WARN'
}

# Maintenance: make sure everything that starts the stack at boot/logon exists
# and is enabled. Disabled tasks are re-enabled; missing logon tasks are recreated
# for the user recorded at install (a SYSTEM task has no other way to know who
# that is). Returns a list of problems it could not fix.
function Repair-StartupTasks($state) {
    $left = @()
    Repair-DigiByteLaunch
    Sync-NodeRpcConfig
    Protect-SecretFile $NodeConfig
    Set-AppPins
    Set-NetworkFootprint | Out-Null   # takes effect when IPFS / DigiByte next start
    $want = @($TaskMaint)
    if ("$($state.startOnLogon)" -ne 'False') { $want += @($TaskWallet, $TaskNode) }
    foreach ($name in $want) {
        $task = Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
        if ($task -and $task.State -eq 'Disabled') {
            try { Enable-ScheduledTask -TaskName $name | Out-Null; Log "start-up task '$name' was disabled - re-enabled." 'WARN' } catch { $left += "could not re-enable start-up task '$name': $($_.Exception.Message)" }
            continue
        }
        if ($task) { continue }
        if ($name -eq $TaskMaint) { continue }   # we are running from it; nothing to repair
        if (-not $state.user) { $left += "start-up task '$name' is missing - re-run the installer to recreate it."; continue }
        try {
            if ($name -eq $TaskNode) { Register-NodeLaunchTask $state.user }
            else { Register-GuardedLogonTask $TaskWallet (Get-DigiByteQt) $DigiByteDir 'digibyte-qt' (Get-DgbQtArgs) $state.user }
            Log "start-up task '$name' was missing - recreated for $($state.user)." 'WARN'
        } catch { $left += "could not recreate start-up task '$name': $($_.Exception.Message)" }
    }
    return $left
}

function Open-Port($name, $proto, $port) {
    if (-not (Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -DisplayName $name -Direction Inbound -Action Allow -Protocol $proto -LocalPort $port | Out-Null
        Log "  + firewall: allowed inbound $proto $port"
    }
}
function Ensure-Firewall {
    $p = Get-NodePorts
    Open-Port "DigiStamp IPFS swarm (TCP $($p.ipfs))" TCP $p.ipfs
    Open-Port "DigiStamp IPFS swarm (UDP $($p.ipfs))" UDP $p.ipfs
    Open-Port "DigiByte P2P (TCP $($p.dgb))"        TCP $p.dgb
    # Backstop: the programs are pre-authorized before they are first launched, but
    # re-assert it here so a repair run fixes an install whose rules were removed or
    # whose exe moved. Port rules alone never suppress the per-program popup.
    Add-IpfsFirewallRules
}

# Best-effort automatic router port-forward via UPnP (IGD). Opens 4001 TCP/UDP
# (IPFS/DigiAsset hosting - what the pool verifies) and 12024 TCP (DigiByte P2P).
# Many home routers support this; if UPnP is off/unsupported it just no-ops and
# the user forwards manually. DigiByte's own upnp=1 also maps 12024 on its own.
function Invoke-UpnpForward {
    $ip = Get-LocalIPv4
    if (-not $ip) { Log '  UPnP: could not determine this PC''s LAN IP - skipping.' 'WARN'; return $false }
    $p = Get-NodePorts
    $maps = @(
        @{ port = $p.ipfs; proto = 'TCP'; desc = 'DigiAsset-IPFS' },
        @{ port = $p.ipfs; proto = 'UDP'; desc = 'DigiAsset-IPFS-QUIC' },
        @{ port = $p.dgb;  proto = 'TCP'; desc = 'DigiByte-P2P' }
    )
    $any = $false
    try {
        $nat = New-Object -ComObject HNetCfg.NATUPnP
        $col = $nat.StaticPortMappingCollection
        if ($null -eq $col) { Log '  UPnP: no UPnP router found (enable UPnP on the router, or forward manually).' 'WARN'; return $false }
        foreach ($m in $maps) {
            try {
                $col.Add($m.port, $m.proto, $m.port, $ip, $true, ('DigiStamp ' + $m.desc)) | Out-Null
                Log ("  UPnP: mapped {0} {1} -> {2}" -f $m.proto, $m.port, $ip) 'OK'
                $any = $true
            } catch {
                Log ("  UPnP: router refused {0} {1} (forward it manually)" -f $m.proto, $m.port) 'WARN'
            }
        }
    } catch {
        Log '  UPnP: not available on this network - forward ports manually (see summary).' 'WARN'
        return $false
    }
    return $any
}

# Pre-authorize an app in Windows Firewall so Windows does NOT pop the "Do you
# want to allow this app?" dialog the first time the app listens. Adding an
# allow rule for the program before it starts suppresses that prompt.
function Add-ProgramAllowRule($name, $exePath) {
    if (-not $exePath -or -not (Test-Path $exePath)) { return }
    try { $exePath = (Resolve-Path -LiteralPath $exePath).Path } catch {}
    $disp = "DigiStamp allow $name"
    $existing = Get-NetFirewallRule -DisplayName $disp -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($existing) {
        # An app upgrade moves the exe, and a rule still pointing at the OLD path
        # authorizes nothing - Windows prompts again for the new binary while the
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

# Pre-authorize IPFS so port 4001 never raises a "Windows Security Alert".
#
# The Open-Port 4001 rules do NOT prevent that popup: Windows prompts PER PROGRAM,
# not per port, so a listening binary with no program rule is prompted for even when
# the port is already open. It is the kubo daemon bundled INSIDE IPFS Desktop - not
# the Electron app - that binds 4001, and its path moves with every IPFS Desktop
# version, so find whatever ipfs.exe is actually shipped rather than hard-coding it.
#
# MUST run after the install (the exe has to exist) but BEFORE the first launch -
# once the daemon binds the port with no rule, the prompt has already appeared.
function Add-IpfsFirewallRules {
    $exe = Get-IpfsDesktopExe
    if (-not $exe) { Log '  (IPFS Desktop not found - firewall pre-authorization skipped)' 'WARN'; return }
    Add-ProgramAllowRule 'IPFS Desktop' $exe

    $root = Split-Path $exe -Parent
    $kubo = @()
    try { $kubo = @(Get-ChildItem -LiteralPath $root -Filter 'ipfs.exe' -Recurse -Force -ErrorAction SilentlyContinue | Select-Object -First 4) } catch {}
    if ($kubo.Count -eq 0) {
        Log '  (bundled kubo ipfs.exe not found under IPFS Desktop - port 4001 may prompt once)' 'WARN'
        return
    }
    $n = 0
    foreach ($k in $kubo) { $n++; Add-ProgramAllowRule "IPFS kubo daemon $n" $k.FullName }
}

# The node/pool exes are MSVC-built and need the Visual C++ x64 runtime
# (MSVCP140.dll, VCRUNTIME140*.dll). Fresh Windows often lacks it, which makes
# DigiAssetWindows.exe fail to launch - so install it if missing.
function Ensure-VCRuntime {
    $sys = Join-Path $env:SystemRoot 'System32'
    if ((Test-Path (Join-Path $sys 'msvcp140.dll')) -and (Test-Path (Join-Path $sys 'vcruntime140.dll'))) {
        Log '  Visual C++ x64 runtime already present.' 'OK'; return
    }
    Log '  Visual C++ x64 runtime missing - installing (the node needs MSVCP140.dll)...'
    $vc = Join-Path $Tmp 'vc_redist.x64.exe'
    if (-not (Get-File 'https://aka.ms/vs/17/release/vc_redist.x64.exe' $vc)) {
        throw 'could not download the Visual C++ x64 runtime (vc_redist.x64.exe).'
    }
    # Microsoft signs it; anything else is not what we asked for.
    # $Tmp is the admin-only download folder, so the file can't be swapped between
    # this check and the launch below (or have a DLL planted beside it).
    $sigv = Get-AuthenticodeSignature -FilePath $vc
    if ($sigv.Status -ne 'Valid' -or $sigv.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') {
        Remove-Item $vc -Force -ErrorAction SilentlyContinue
        throw "the downloaded vc_redist.x64.exe is not signed by Microsoft (signature: $($sigv.Status)) - not run."
    }
    $proc = Start-Process -FilePath $vc -ArgumentList @('/install','/quiet','/norestart') -Wait -PassThru
    $rc = $proc.ExitCode
    if ($rc -eq 0 -or $rc -eq 3010 -or $rc -eq 1638) {
        Log ("  + Visual C++ x64 runtime installed (exit {0})." -f $rc) 'OK'
        if ($rc -eq 3010) { Log '  (a reboot will finalize the VC++ runtime; the node still runs now.)' 'WARN' }
    } else {
        throw "Visual C++ runtime install failed (exit code $rc)."
    }
}

# ---------------------------------------------------------------------------
#  Service health probes
# ---------------------------------------------------------------------------
# DigiByte sync progress via RPC. Returns $null if it can't be reached.
function Get-DigiByteProgress {
    $cfg = Read-Conf $DgbConf
    if (-not $cfg['rpcuser']) { return $null }
    $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
    try {
        $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
        $r = Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType 'text/plain' `
                -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 8 `
                -Body '{"jsonrpc":"1.0","id":"m","method":"getblockchaininfo","params":[]}'
        return [double]$r.result.verificationprogress
    } catch { return $null }
}
# What DigiByte is doing right now: 'ready', 'not running', 'not answering yet' (running,
# RPC not open yet), or its own start-up step - until start-up is finished RPC answers
# error -28 with "Loading block index...", "Verifying blocks...", "Loading wallet..." etc.
function Get-DigiByteState {
    if (-not (Test-ProcRunning 'digibyte-qt') -and -not (Test-ProcRunning 'digibyted')) { return 'not running' }
    $cfg = Read-Conf $DgbConf
    $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
    try {
        $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
        Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType 'text/plain' `
            -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 8 `
            -Body '{"jsonrpc":"1.0","id":"m","method":"getblockchaininfo","params":[]}' | Out-Null
        return 'ready'
    } catch {
        $body = "$($_.ErrorDetails.Message)"
        if (-not $body) {
            try { $body = (New-Object IO.StreamReader($_.Exception.Response.GetResponseStream())).ReadToEnd() } catch {}
        }
        $msg = $null
        try { $msg = ($body | ConvertFrom-Json).error.message } catch {}
        if ($msg) { return ($msg -replace '\u2026', '...').Trim() }
        return 'not answering yet'
    }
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

# Same as Invoke-DgbRpc but aimed at a NAMED wallet. Wallet calls like getnewaddress
# are rejected on the base endpoint when more than one wallet is loaded, so anything
# wallet-specific has to name the wallet in the URL.
function Invoke-DgbWalletRpc([string]$wallet, [string]$method, [string]$paramsJson = '[]') {
    $cfg = Read-Conf $DgbConf
    $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
    $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
    $body = '{"jsonrpc":"1.0","id":"setup","method":"' + $method + '","params":' + $paramsJson + '}'
    $uri = "http://127.0.0.1:$port/wallet/" + [uri]::EscapeDataString($wallet)
    $r = Invoke-RestMethod -Uri $uri -Method Post -ContentType 'text/plain' `
            -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 20 -Body $body
    return $r.result
}

# Settle on the DigiByte address the pool pays hosting earnings to.
#
# If the caller passed -PayoutAddress we use it. Otherwise we CREATE one in the
# DigiByte wallet this installer just set up on this PC. That wallet belongs to the
# user, runs on their machine, and only they hold its keys - so it is a correct
# payout destination, and it removes the one question a non-technical user could not
# answer during setup ("paste a DigiByte address"). Nobody has to already own a
# wallet, find an address, or risk mistyping one; the earnings simply arrive in the
# DigiByte wallet on their desktop.
#
# Needs DigiByte RPC up and a wallet loaded, so call it after Wait-ForDigiByteRpc +
# Ensure-DigiByteWallet and before Write-NodeConfig (which writes it to config.cfg).
# The payout address already in config.cfg (psp2 = DigiStamp slot, psp1 = legacy), or ''
# when there is none or it is not a valid DigiByte address.
function Get-ExistingPayoutAddress {
    try {
        $c = Read-Conf $NodeConfig
        foreach ($k in 'psp2payout', 'psp1payout') {
            $v = "$($c[$k])".Trim()
            if ($v -match '^(D|S|dgb1)[0-9A-Za-z]{6,90}$') { return $v }
        }
    } catch {}
    return ''
}

function Resolve-PayoutAddress {
    if ($script:PayoutAddress -match '^(D|S|dgb1)[0-9A-Za-z]{6,90}$') {
        Log "  payout address (supplied): $script:PayoutAddress" 'OK'
        return
    }
    if ($script:PayoutAddress) {
        Log "  ignoring -PayoutAddress '$script:PayoutAddress' - not a valid DigiByte address." 'WARN'
        $script:PayoutAddress = ''
    }
    # Re-run (also unattended): keep the address already configured rather than creating a
    # new one, which would move the earnings address and re-register with the pool.
    $existing = Get-ExistingPayoutAddress
    if ($existing) {
        $script:PayoutAddress = $existing
        Log "  payout address (already configured): $existing" 'OK'
        return
    }

    $wallet = ''
    try { $w = @(Invoke-DgbRpc 'listwallets'); if ($w.Count -gt 0) { $wallet = "$($w[0])" } } catch {}

    # Taproot is bech32m. A wallet setup creates is a descriptor wallet, which makes one;
    # an older (legacy) wallet can't, and then a standard address is made instead.
    $taproot = ($script:PayoutAddressType -eq 'Taproot')

    # The wallet can still be finishing its first load right after createwallet, so
    # give it a few tries rather than dropping the user into an unpaid install.
    for ($try = 1; $try -le 5; $try++) {
        $params = if ($taproot) { '["DigiAsset hosting payout","bech32m"]' } else { '["DigiAsset hosting payout"]' }
        try {
            $addr = if ($wallet) { Invoke-DgbWalletRpc $wallet 'getnewaddress' $params }
                    else         { Invoke-DgbRpc 'getnewaddress' $params }
            $addr = ("$addr").Trim()
            if ($addr -match '^(D|S|dgb1)[0-9A-Za-z]{6,90}$') {
                $script:PayoutAddress = $addr
                $kind = if ($addr -like 'dgb1p*') { 'Taproot payout address' } else { 'payout address' }
                Log "  $kind created in your own DigiByte wallet: $addr" 'OK'
                Log '  earnings arrive in the DigiByte wallet on this PC - no address to paste, nothing to set up.'
                return
            }
        } catch {
            $err = "$($_.Exception.Message) $($_.ErrorDetails.Message)"   # RPC's own message is in the body
            if (-not $_.ErrorDetails.Message) {
                try { $err += ' ' + (New-Object IO.StreamReader($_.Exception.Response.GetResponseStream())).ReadToEnd() } catch {}
            }
            if ($taproot -and $err -match 'bech32m|[Ll]egacy') {
                Log '  this wallet is an older kind that cannot make Taproot addresses - making a standard one instead.' 'WARN'
                $taproot = $false; continue
            }
            if ($try -eq 5) { Log "  could not create a payout address: $($_.Exception.Message)" 'WARN' }
        }
        Start-Sleep 3
    }

    # Non-fatal on purpose: hosting still works and still helps the network, and a
    # half-finished install is worse for the user than an unpaid one. The summary
    # calls this out, and re-running the installer fixes it.
    Log '  NO payout address could be created - this node will host but will NOT be paid.' 'WARN'
    Log '  the maintenance run retries this automatically; no action needed from you.' 'WARN'
}

# Maintenance self-heal for the case above: config.cfg has no payout address because
# DigiByte RPC was not answering when the installer needed it. Left alone the node
# would host forever without ever being paid, and nothing would tell the user why -
# so every maintenance run retries it once DigiByte is up. No-op when already set.
function Repair-PayoutAddress {
    if (-not (Test-Path $NodeConfig)) { return }
    $raw = ''
    try { $raw = Get-Content -LiteralPath $NodeConfig -Raw } catch { return }
    if ($raw -match '(?m)^\s*psp2payout\s*=\s*\S') { return }   # already has a real value

    Ensure-DigiByteWallet
    $script:PayoutAddress = ''
    Resolve-PayoutAddress
    if ($script:PayoutAddress -notmatch '^(D|S|dgb1)[0-9A-Za-z]{6,90}$') { return }

    # Replace the commented placeholder in place so the surrounding documentation
    # comments survive; append only if the key is absent entirely.
    $out = @(); $set2 = $false; $set0 = $false
    foreach ($ln in (Get-Content -LiteralPath $NodeConfig)) {
        if ($ln -match '^\s*#?\s*psp2payout\s*=') {
            if (-not $set2) { $out += "psp2payout=$script:PayoutAddress"; $set2 = $true }
            continue
        }
        if ($ln -match '^\s*#?\s*psp0payout\s*=') {
            if (-not $set0) { $out += "psp0payout=$script:PayoutAddress"; $set0 = $true }
            continue
        }
        $out += $ln
    }
    if (-not $set2) { $out += "psp2payout=$script:PayoutAddress" }
    if (-not $set0) { $out += "psp0payout=$script:PayoutAddress" }
    try {
        Set-Content -LiteralPath $NodeConfig -Value $out -Encoding ASCII
        Log "  self-heal: payout address set to $script:PayoutAddress (node registers with the pool on its next restart)." 'OK'
    } catch { Log "  could not write the payout address into config.cfg: $($_.Exception.Message)" 'WARN' }
}

# Ensure a DigiByte wallet exists + is loaded. Modern DigiByte Core (Bitcoin Core
# base) does NOT auto-create one, so a fresh node has no wallet - the node can't
# get a payout address and the user has nothing to receive into. Idempotent: if a
# wallet is already loaded it returns; otherwise it loads the default 'digiasset'
# wallet if present, else creates it. Needs DigiByte RPC to be responding.
function Ensure-DigiByteWallet {
    try { $loaded = @(Invoke-DgbRpc 'listwallets'); if ($loaded.Count -gt 0) { return } }
    catch { return }   # RPC not ready yet - a later cycle will handle it
    try { Invoke-DgbRpc 'loadwallet' '["digiasset"]' | Out-Null; Log '  loaded DigiByte wallet "digiasset".' 'OK'; return } catch {}
    try {
        Invoke-DgbRpc 'createwallet' '["digiasset"]' | Out-Null
        Log '  created a DigiByte wallet ("digiasset"). ENCRYPT it + back up wallet.dat (see the notes at the end).' 'OK'
    } catch { Log "  could not create a DigiByte wallet yet (will retry): $($_.Exception.Message)" 'WARN' }
}

# Ask everything the install needs BEFORE any of it starts.
#
# The install runs 20-40 minutes and is meant to be walk-away. Prompts scattered
# through it were worse than either extreme: the operator had to babysit the whole
# run in case a question arrived fifteen minutes in. So every decision that is
# genuinely the user's is collected here, in one block, and nothing after this point
# stops to ask anything.
#
# Only three things qualify. The payout address, because it is their money and they
# may already have a wallet - though ENTER accepts one created on this PC, which is
# right for most people. Windows auto-login, because it needs their Windows password
# (typed into Microsoft's Autologon, never into this script) and without it the node
# stays down after every reboot. And wallet encryption, because a passphrase they
# forget destroys the earnings with no recovery, so it cannot be defaulted either way.
#
# Everything else stays automatic: the pool URL default is right for anyone not
# running their own pool, and full-vs-lean is decided by measuring free disk, which
# is a better answer than asking someone who has no way to judge.
function Get-InstallAnswers {
    if (-not [Environment]::UserInteractive) { return }   # scheduled + service runs never prompt

    Write-Host ''
    Write-Host '=== A few questions before we start ===' -ForegroundColor Cyan
    Write-Host 'After this the install runs on its own - nothing else will interrupt you.' -ForegroundColor Gray
    Write-Host ''

    # --- 1. Payout address (skipped when -PayoutAddress was passed) ----------
    if (-not $script:PayoutAddress) {
        # A re-run must not quietly swap the payout address: ENTER used to mean "make a new
        # one" every time, so each "safe re-run" moved the earnings address and re-registered
        # the node with the pool. With an address already in config.cfg, ENTER keeps it.
        $existing = Get-ExistingPayoutAddress
        Write-Host '1) Where should your hosting earnings be paid?' -ForegroundColor White
        if ($existing) {
            Write-Host "   Press ENTER to keep your current payout address: $existing" -ForegroundColor Gray
            Write-Host '   Or paste a different address you control (D..., S..., dgb1...).' -ForegroundColor Gray
        } else {
            Write-Host '   Press ENTER to create an address in the DigiByte wallet on this PC (recommended -' -ForegroundColor Gray
            Write-Host '   only you hold its keys). Or paste an address you already control (D..., S..., dgb1...).' -ForegroundColor Gray
        }
        for ($t = 0; $t -lt 5; $t++) {
            $a = ("$(Read-Host '   Payout address (or press Enter)')").Trim()
            if (-not $a) {
                if ($existing) {
                    $script:PayoutAddress = $existing
                    Write-Host '   OK - keeping your current payout address.' -ForegroundColor Green
                } else {
                    Write-Host '   OK - one will be created in your wallet on this PC.' -ForegroundColor Green
                    if (-not $script:PayoutAddressType) {
                        Write-Host '   Press ENTER for a standard address (dgb1q...), or type T for a Taproot address' -ForegroundColor Gray
                        Write-Host '   (dgb1p...). Both are equally safe - same wallet, same keys.' -ForegroundColor Gray
                        if ("$(Read-Host '   Address type (Enter or T)')".Trim() -match '^[Tt]') {
                            $script:PayoutAddressType = 'Taproot'
                            Write-Host '   OK - a Taproot address (dgb1p...).' -ForegroundColor Green
                        } else { $script:PayoutAddressType = 'Standard' }
                    }
                }
                break
            }
            if ($a -match '^(D|S|dgb1)[0-9A-Za-z]{6,90}$') {
                # Read it back: the format check cannot catch a truncated or transposed
                # paste, and a wrong address means the earnings go to a stranger.
                Write-Host "   Earnings will go to: $a" -ForegroundColor Cyan
                if ((Read-Host '   Is that exactly right? (Y/n)') -notmatch '^[Nn]') { $script:PayoutAddress = $a; break }
                Write-Host '   OK - paste it again.' -ForegroundColor Yellow
                continue
            }
            Write-Host '   That does not look like a DigiByte address. Try again, or press Enter to have one made.' -ForegroundColor Yellow
        }
    } else {
        Log "  payout address supplied on the command line: $script:PayoutAddress"
    }

    # --- 2. Auto-login (so the node survives a reboot) ------------------------
    Request-Autologon

    # --- 3. Wallet encryption ----------------------------------------------
    if ($NoEncryptPrompt) { return }
    Write-Host ''
    Write-Host '3) Encrypt the DigiByte wallet on this PC?' -ForegroundColor White
    Write-Host '   A passphrase is then needed to SPEND earnings, so someone with access to this PC' -ForegroundColor Gray
    Write-Host '   cannot drain it. RECEIVING payouts still works normally either way.' -ForegroundColor Gray
    Write-Host '   WRITE THE PASSPHRASE DOWN. If you lose it the coins are GONE - there is no reset,' -ForegroundColor Yellow
    Write-Host '   no recovery, and nobody can help you.' -ForegroundColor Yellow
    if (-not $EncryptWallet) {
        if ((Read-Host '   Encrypt the wallet? (y/N)') -notmatch '^[Yy]') {
            Write-Host '   Skipping. You can do it any time in DigiByte-Qt: Settings > Encrypt Wallet.' -ForegroundColor Gray
            return
        }
    }
    for ($i = 0; $i -lt 3; $i++) {
        $sec1 = Read-Host '   Enter a wallet passphrase' -AsSecureString
        $sec2 = Read-Host '   Re-enter to confirm'       -AsSecureString
        $b1 = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec1)
        $b2 = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec2)
        try {
            $p1 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($b1)
            $p2 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($b2)
            if ($p1 -ne $p2)      { Write-Host '   Passphrases do not match - try again.' -ForegroundColor Yellow; continue }
            if ($p1.Length -lt 8) { Write-Host '   Please use at least 8 characters.'     -ForegroundColor Yellow; continue }
            $script:WalletPassphrase = $sec1
            Write-Host '   Got it - the wallet is encrypted near the end of the install.' -ForegroundColor Green
            return
        } finally {
            [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($b1)
            [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($b2)
        }
    }
    Write-Host '   Could not set a passphrase - continuing WITHOUT encryption.' -ForegroundColor Yellow
    Write-Host '   Do it later in DigiByte-Qt: Settings > Encrypt Wallet.' -ForegroundColor Yellow
}

# Offer to encrypt the payout wallet during an interactive install. Encrypting
# protects the earnings on this box (a passphrase is required to SPEND; receiving
# still works with no passphrase). Skips silently when non-interactive, already
# encrypted, or the wallet/RPC isn't ready. The passphrase is never stored or
# logged. encryptwallet stops DigiByte, so we restart the wallet afterward.
function Protect-Wallet {
    # Never prompts. The passphrase was collected by Get-InstallAnswers before any
    # install work began; $null here means the operator declined or this run is
    # non-interactive. Applied at this point because encryptwallet needs a wallet,
    # which does not exist until DigiByte Core is installed and answering RPC.
    if (-not $script:WalletPassphrase) { return }
    Ensure-DigiByteWallet
    $wi = $null
    try { $wi = Invoke-DgbRpc 'getwalletinfo' } catch { return }   # no wallet/RPC yet
    if ($null -ne $wi -and $null -ne $wi.unlocked_until) { Log '  wallet is already encrypted - good.' 'OK'; return }

    $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($script:WalletPassphrase)
    try {
        $p1 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr)
        # JSON-escape backslash first, then double-quote, so odd passphrases survive.
        $esc = ($p1 -replace '\\', '\\\\') -replace '"', '\"'
        Invoke-DgbRpc 'encryptwallet' ('["' + $esc + '"]') | Out-Null
        Log '  wallet ENCRYPTED. DigiByte is restarting to apply the change.' 'OK'
        $p1 = $null; $esc = $null
        Start-Sleep -Seconds 5
        for ($w = 0; $w -lt 30 -and (Test-ProcRunning 'digibyte-qt'); $w++) { Start-Sleep -Seconds 1 }
        Start-DigiByteWallet | Out-Null
        Wait-ForDigiByteRpc 180 | Out-Null
    } catch {
        Log "  encryptwallet failed: $($_.Exception.Message). Encrypt later in DigiByte-Qt (Settings > Encrypt Wallet)." 'WARN'
    } finally {
        # Drop the plaintext copy and the SecureString the moment we are done with it,
        # rather than leaving either alive for the rest of the run.
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr)
        $script:WalletPassphrase = $null
    }
}
# Is IPFS's API answering? The IPFS Desktop window and tray icon appear before its engine
# (kubo) is up, and stay when kubo failed to start, so the app being open says nothing.
# The reason of the last failure is kept in $script:IpfsApiError for messages.
$script:IpfsApiError = ''
function Test-IpfsUp {
    $api = Get-IpfsApi
    try {
        Invoke-RestMethod -Uri ($api + 'id') -Method Post -TimeoutSec 15 | Out-Null   # a busy node with thousands of pins can be slow
        $script:IpfsApiError = ''; return $true
    } catch { $script:IpfsApiError = "$($_.Exception.Message)"; return $false }
}
# Why IPFS isn't answering, in words someone can act on.
function Get-IpfsDownReason {
    $api = Get-IpfsApi
    if (-not (Test-ProcRunning 'ipfs') -and (Test-ProcRunning 'IPFS Desktop')) {
        return "IPFS Desktop is open but its IPFS engine is not running - open IPFS Desktop and look at its Status page for the error (API $api)"
    }
    if (-not (Test-ProcRunning 'IPFS Desktop') -and -not (Test-ProcRunning 'ipfs')) { return 'IPFS Desktop is not running' }
    return "its API at $api did not answer: $script:IpfsApiError"
}
function Test-ProcRunning($name) { return [bool](Get-Process $name -ErrorAction SilentlyContinue) }

# --- Dependency waits -------------------------------------------------------
# The DigiAsset node depends on BOTH IPFS (it bootstraps its DB over IPFS and
# pins content) and DigiByte Core RPC (it reads the chain). Starting the node
# before those are ready is what causes "IPFS Exception: Timeout". These poll
# until the dependency is ready (or a timeout), so we never launch the node
# into a dependency that isn't up yet.
function Wait-ForIpfs([int]$timeoutSec = 300) {
    $tries = [Math]::Max(1, [int]($timeoutSec / 3))
    for ($i = 0; $i -lt $tries; $i++) {
        if (Test-IpfsUp) { return $true }
        Start-Sleep -Seconds 3
    }
    return (Test-IpfsUp)
}
# DigiByte RPC just needs to RESPOND - the node then follows the sync as it
# progresses, so we do NOT wait for a full sync (that takes hours/days).
function Wait-ForDigiByteRpc([int]$timeoutSec = 300) {
    $tries = [Math]::Max(1, [int]($timeoutSec / 3))
    for ($i = 0; $i -lt $tries; $i++) {
        if ($null -ne (Get-DigiByteProgress)) { return $true }
        Start-Sleep -Seconds 3
    }
    return ($null -ne (Get-DigiByteProgress))
}

# ---------------------------------------------------------------------------
#  Component installers / updaters
# ---------------------------------------------------------------------------
# Where is digibyted.exe? Remembered at install time, else discovered under the
# install dir, else the standard NSIS location.
# The marker sits in the admin-only state\ folder, and anything run as SYSTEM is
# also checked with Test-ExeAdminOnly (Start-DigiByte).
function Get-Digibyted {
    if (Test-Path $DgbExeMarker) {
        $p = (Get-Content $DgbExeMarker -Raw).Trim()
        if ($p -and (Test-Path -LiteralPath $p -PathType Leaf)) { return $p }
    }
    $found = Find-DigiByteExe 'digibyted.exe'
    if ($found) { return $found }
    return $DgbExeDefault
}
# A DigiByte exe under $DigiByteDir, looking only where the installer puts its
# program files - never in the data or wallet-backups folders, which the node's user
# can write to (and which hold some 25 million blocks' worth of files to walk).
function Find-DigiByteExe([string]$leaf) {
    foreach ($c in @((Join-Path $DigiByteDir $leaf), (Join-Path $DigiByteDir "daemon\$leaf"), (Join-Path $DigiByteDir "bin\$leaf"))) {
        if (Test-Path -LiteralPath $c -PathType Leaf) { return $c }
    }
    $skip = @((Join-Path $DigiByteDir 'Data'), (Join-Path $DigiByteDir 'wallet-backups'), $DgbData) | Where-Object { $_ } | ForEach-Object { $_.TrimEnd('\') + '\' }
    $hit = Get-ChildItem -LiteralPath $DigiByteDir -Recurse -Depth 2 -Filter $leaf -ErrorAction SilentlyContinue |
           Where-Object { $f = $_.FullName; -not ($skip | Where-Object { $f.StartsWith($_, [StringComparison]::OrdinalIgnoreCase) }) } |
           Select-Object -First 1
    if ($hit) { return $hit.FullName }
    return $null
}

function Resolve-DigiByteAsset($tag) {
    # DigiByte ships a win64 NSIS installer (â€¦-win64-setup.exe), not a zip.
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
    if ($msg -match 'virus|potentially unwanted') {
        return "antivirus blocked the DigiByte installer ($msg). This is a known false positive for the official DigiByte Core release. In Windows Security > Virus & threat protection > Protection history, choose Allow for the DigiByte item (or allow it in your antivirus), then run the same one-liner again."
    }
    return $msg
}

# Download the DigiByte win64 setup.exe and install it silently into $DigiByteDir,
# then discover and remember the digibyted.exe path.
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
            # No checksum to compare with (GitHub API unreachable and no SHA256SUMS in
            # the release): this installer runs as SYSTEM, so don't take it on trust.
            Remove-Item $inst -Force -ErrorAction SilentlyContinue
            throw 'no published DigiByte checksum could be fetched to verify the installer - nothing was installed. Try again later (GitHub API limits reset hourly).'
        }

        # NSIS silent install. /D=<dir> MUST be the last arg and cannot be quoted, so
        # the install dir must have no spaces (default C:\DigiByte is fine).
        Log "  installing DigiByte $($asset.ver) silently to $DigiByteDir (this can take a minute)..."
        try { $proc = Start-Process -FilePath $inst -ArgumentList @('/S', "/D=$DigiByteDir") -Wait -PassThru -ErrorAction Stop }
        catch { throw (Get-AvBlockMessage $_.Exception.Message) }
        if ($proc -and $proc.ExitCode -ne 0) {
            throw "DigiByte installer exited with code $($proc.ExitCode) - the install may be incomplete (locked files?)."
        }
    } finally {
        Remove-Item $inst -Force -ErrorAction SilentlyContinue
        if ($excluded) { Remove-DefenderExclusion $dlDir }
    }
    Start-Sleep -Seconds 3
    $found = Find-DigiByteExe 'digibyted.exe'
    if (-not $found) { throw "DigiByte installed but digibyted.exe was not found under $DigiByteDir." }
    Ensure-Dir (Split-Path -Parent $DgbExeMarker)
    Set-Content -Path $DgbExeMarker -Value $found -Encoding UTF8
    Protect-DigiByteDir   # a fresh $DigiByteDir: program files admin-only from the start
    Log "  + DigiByte $($asset.ver) -> $found" 'OK'
    Set-DigiByteShortcuts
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

function Stop-DigiByteGracefully {
    $cfg = Read-Conf $DgbConf
    if ($cfg['rpcuser']) {
        $port = $RpcPort; if ($cfg['rpcport']) { try { $port = [int]$cfg['rpcport'] } catch {} }
        try {
            $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($cfg['rpcuser']):$($cfg['rpcpassword'])"))
            Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType 'text/plain' `
                -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 8 `
                -Body '{"jsonrpc":"1.0","id":"stop","method":"stop","params":[]}' | Out-Null
        } catch {}
    }
    # Wait for BOTH the daemon and the GUI wallet to exit (either can be the one
    # running). DigiByte flushes its chainstate and wallets on the way out, and a big
    # node can take minutes; the 9.26.6 notes say to "stop the old node normally and
    # wait for it to exit". So wait up to 5 min, and only then force-kill whatever is
    # left (a locked digibyte-qt.exe would otherwise leave a half-updated install) -
    # loudly, because a hard kill can mean a long chainstate rebuild on next start.
    $t0 = Get-Date
    while (((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')) -and ((Get-Date) - $t0).TotalSeconds -lt 300) { Start-Sleep -Seconds 2 }
    if ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')) {
        Log '  DigiByte did not exit within 5 min of RPC stop - forcing it. Expect a longer start-up check next time.' 'WARN'
        Get-Process digibyted, digibyte-qt -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    } else {
        Log ("  DigiByte stopped cleanly after {0:N0}s." -f ((Get-Date) - $t0).TotalSeconds) 'OK'
    }
}

# Back up every loaded wallet before DigiByte is updated - step 2 of the v9.26.6
# upgrade notes. backupwallet writes a consistent copy while the node runs, needs
# no passphrase for an encrypted wallet, and the copy stays encrypted. Kept in
# <DigiByteDir>\wallet-backups, newest 10 per wallet. Never fatal: a failed backup
# is logged, and the caller decides whether to go on.
function Backup-DigiByteWallets([string]$why) {
    $dir = Join-Path $DigiByteDir 'wallet-backups'
    $ok = $true
    try {
        Ensure-Dir $dir
        $wallets = @(Invoke-DgbRpc 'listwallets')
        foreach ($w in $wallets) {
            $name = if ("$w") { "$w" } else { 'default' }
            $safe = ($name -replace '[^A-Za-z0-9_.-]', '_')
            $dest = Join-Path $dir ("{0}-{1}-{2:yyyyMMdd-HHmmss}.dat" -f $safe, $why, (Get-Date))
            # JSON-escape the Windows path (backslashes) for the RPC parameter.
            $p = '["' + ($dest -replace '\\', '\\') + '"]'
            try { Invoke-DgbWalletRpc "$w" 'backupwallet' $p | Out-Null; Log "  wallet '$name' backed up -> $dest" 'OK' }
            catch { $ok = $false; Log "  wallet '$name' backup FAILED: $($_.Exception.Message)" 'WARN' }
            Get-ChildItem $dir -Filter "$safe-*.dat" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending |
                Select-Object -Skip 10 | Remove-Item -Force -ErrorAction SilentlyContinue
        }
    } catch { $ok = $false; Log "  wallet backup skipped: $($_.Exception.Message)" 'WARN' }
    return $ok
}

function Start-DigiByte {
    $dgb = Get-Digibyted
    if (-not (Test-Path $dgb)) { return $false }
    # Run as SYSTEM only an exe that nobody but administrators can change, nor plant
    # a DLL beside. Otherwise DigiByte comes back when the node's user logs in.
    if ((Test-IsSystem) -and -not (Test-ExeAdminOnly $dgb)) {
        Log "  not starting $dgb as SYSTEM: it, or its folder, can be changed by accounts other than administrators. It starts when the node's user logs in." 'WARN'
        return $false
    }
    Add-ProgramAllowRule 'DigiByte (digibyted)' $dgb
    if (-not (Test-ProcRunning 'digibyted')) {
        Start-Process $dgb -ArgumentList (Get-DgbQtArgs) -WindowStyle Hidden
    }
    return $true
}

# The GUI wallet (visible, taskbar). Served RPC comes from digibyte-qt with
# server=1 in digibyte.conf. The full DigiByte install puts it at <dir>\digibyte-qt.exe.
function Get-DigiByteQt {
    # An adopted install (Use-ExistingDigiByte): Qt sits one folder above daemon\digibyted.exe.
    $d = Get-Digibyted
    if ($d -and (Test-Path $d)) {
        foreach ($c in @((Join-Path (Split-Path (Split-Path $d)) 'digibyte-qt.exe'), (Join-Path (Split-Path $d) 'digibyte-qt.exe'))) {
            if (Test-Path $c) { return $c }
        }
    }
    $found = Find-DigiByteExe 'digibyte-qt.exe'
    if ($found) { return $found }
    return (Join-Path $DigiByteDir 'digibyte-qt.exe')
}
function Start-DigiByteWallet {
    $qt = Get-DigiByteQt
    if (-not (Test-Path $qt)) { return $false }
    if ((Test-IsSystem) -and -not (Test-ExeAdminOnly $qt)) { Log "  not starting $qt as SYSTEM: it, or its folder, can be changed by accounts other than administrators." 'WARN'; return $false }
    Add-ProgramAllowRule 'DigiByte wallet (digibyte-qt)' $qt
    if (-not (Test-ProcRunning 'digibyte-qt')) {
        # If the Service-mode updater left the headless daemon running, stop it
        # first so the GUI can take the datadir without a lock conflict (they share
        # one datadir; only one may hold it). Via RPC `stop` - a hard kill can
        # corrupt chainstate and force a multi-hour reindex; kill is the fallback.
        if (Test-ProcRunning 'digibyted') { Stop-DigiByteGracefully }
        Start-Process $qt -ArgumentList (Get-DgbQtArgs)   # neither path has spaces
    }
    return $true
}

# NOTE: the headless raw-kubo install path (Get-KuboLatestVersion,
# Resolve-KuboVersion, Install-Ipfs, Initialize-Ipfs, Start-Ipfs) was removed - it
# had no callers left after the switch to IPFS Desktop, which bundles kubo and
# runs it internally on :5001. It survived long enough to make the header docs
# claim a "pinned kubo version" that was never installed. The legacy cleanup it
# left behind IS still needed and lives in Invoke-Install: unregistering the old
# DigiStampIPFS task and clearing a stale machine-level IPFS_PATH.

# --- IPFS Desktop (GUI, tray icon) - the run model used by the installer -----
# The pinned -IpfsDesktopVersion release. Falls back to the predictable
# electron-builder asset URL if the GitHub API is unreachable/rate-limited.
function Get-IpfsDesktopAsset {
    $tag = "v$($IpfsDesktopVersion.TrimStart('v'))"
    try {
        $rel = Invoke-GitHubApi "https://api.github.com/repos/$IpfsDesktopRepo/releases/tags/$tag"
        $a = $rel.assets | Where-Object { $_.name -match 'setup.*win-x64\.exe$' } | Select-Object -First 1
        if (-not $a) { $a = $rel.assets | Where-Object { $_.name -match 'win-x64\.exe$' } | Select-Object -First 1 }
        if ($a) { return @{ url = $a.browser_download_url; name = $a.name; ver = $rel.tag_name.TrimStart('v') } }
    } catch {}
    $v = $tag.TrimStart('v')
    return @{ url = "https://github.com/$IpfsDesktopRepo/releases/download/$tag/ipfs-desktop-setup-$v-win-x64.exe"; name = "ipfs-desktop-setup-$v-win-x64.exe"; ver = $v }
}
# Version of the installed IPFS Desktop ('' if unknown): the exe's file version
# (electron-builder stamps the app version there), else its per-user uninstall entry.
function Get-IpfsDesktopInstalledVersion {
    $exe = Get-IpfsDesktopExe
    if ($exe) {
        try {
            $vi = (Get-Item -LiteralPath $exe).VersionInfo
            foreach ($s in @($vi.ProductVersion, $vi.FileVersion)) {
                $m = [regex]::Match("$s", '^\d+\.\d+\.\d+')
                if ($m.Success) { return $m.Value }
            }
        } catch {}
    }
    try {
        $u = Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*' -ErrorAction SilentlyContinue |
             Where-Object { $_.DisplayName -match '^IPFS Desktop' } | Select-Object -First 1
        if ($u -and $u.DisplayVersion) { return [string]$u.DisplayVersion }
    } catch {}
    return ''
}
# electron-builder publishes latest.yml next to the installer with its base64
# SHA-512. Verify against it; a MISMATCH aborts, an unavailable latest.yml is a
# quiet note (we still downloaded over HTTPS from GitHub).
function Test-IpfsDesktopInstaller($asset, $inst) {
    $want = $null
    try {
        $yml = (Invoke-WebRequest -Uri ($asset.url -replace '/[^/]+$', '/latest.yml') -UseBasicParsing -TimeoutSec 20).Content
        if ($yml -is [byte[]]) { $yml = [Text.Encoding]::UTF8.GetString($yml) }
        $m = [regex]::Match($yml, '(?m)url:\s*' + [regex]::Escape($asset.name) + '\s*[\r\n]+\s*sha512:\s*(\S+)')
        if ($m.Success) { $want = $m.Groups[1].Value }
    } catch {}
    if (-not $want) {
        # No latest.yml checksum: accept only an installer validly code-signed BY the
        # IPFS Desktop publisher - any valid signature at all would let any code-signing
        # certificate holder through. Its Windows builds are signed (Azure code signing,
        # since 0.42) with the subject CN="Protocol Labs, Inc" (that exact name broke
        # auto-update in 0.46.x, see discuss.ipfs.tech "IPFS Desktop v0.46.2 is out").
        # Not verified against a downloaded installer here - if the publisher name
        # changes, this refuses (safe) and the install falls back to the latest.yml
        # checksum on a later try.
        $sigv = Get-AuthenticodeSignature -FilePath $inst
        $subj = "$($sigv.SignerCertificate.Subject)"
        if ($sigv.Status -eq 'Valid' -and $subj -match '(^|,\s*)(CN|O)="?Protocol Labs,? Inc') { Log "  IPFS Desktop installer signature valid ($subj)." 'OK'; return }
        Remove-Item $inst -Force -ErrorAction SilentlyContinue
        throw "no published IPFS Desktop checksum could be fetched and the installer is not code-signed by Protocol Labs (signature: $($sigv.Status), $subj) - aborting. Try again later."
    }
    $sha = [Security.Cryptography.SHA512]::Create()
    $fs = [IO.File]::OpenRead($inst)
    try { $got = [Convert]::ToBase64String($sha.ComputeHash($fs)) } finally { $fs.Dispose(); $sha.Dispose() }
    if ($got -ne $want) { Remove-Item $inst -Force -ErrorAction SilentlyContinue; throw 'IPFS Desktop checksum mismatch - aborting.' }
    Log '  IPFS Desktop checksum verified (SHA-512).' 'OK'
}
# Installs IPFS Desktop, or upgrades an install older than -IpfsDesktopVersion.
# Returns the version now installed.
function Install-IpfsDesktop {
    $want = $IpfsDesktopVersion.TrimStart('v')
    $have = ''
    if (Test-IpfsDesktopInstalled) {
        $have = Get-IpfsDesktopInstalledVersion
        if (-not $have) { Log '  IPFS Desktop already installed (version unknown - leaving it).' 'OK'; return 'installed' }
        if (-not (Test-Newer $want $have)) { Log "  IPFS Desktop $have already installed." 'OK'; return $have }
        Log "  IPFS Desktop $have is older than $want - upgrading..."
    }
    $asset = Get-IpfsDesktopAsset
    Initialize-Tmp   # admin-only when elevated; the user's own %TEMP% otherwise
    $inst = Join-Path $Tmp $asset.name
    if (-not (Get-File $asset.url $inst)) {
        if ($have) { Log "  could not download IPFS Desktop $want - keeping $have for now." 'WARN'; return $have }
        throw "could not download IPFS Desktop from $($asset.url)"
    }
    Test-IpfsDesktopInstaller $asset $inst
    if ($have) {
        # Close the running app so the installer can replace its files; the caller
        # starts it again afterwards. Ask kubo to shut down cleanly first (flushes
        # its datastore), then close IPFS Desktop and anything left over.
        try { Invoke-RestMethod -Uri 'http://127.0.0.1:5001/api/v0/shutdown' -Method Post -TimeoutSec 15 | Out-Null } catch {}
        for ($i = 0; $i -lt 30 -and (Get-Process 'ipfs' -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Seconds 1 }
        Get-Process 'IPFS Desktop','ipfs' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 3
    }
    Log "  installing IPFS Desktop $($asset.ver) silently (this can take a minute)..."
    # electron-builder NSIS: /S = silent. It installs per-user, registers its own
    # login auto-start, launches the app, and runs kubo internally on :5001.
    # Run it via `start` in a SEPARATE console so the app it auto-launches doesn't
    # dump its Electron logs into OUR installer window.
    Start-Process -FilePath 'cmd.exe' -ArgumentList "/c start `"`" /wait `"$inst`" /S" -WindowStyle Hidden -Wait
    Start-Sleep -Seconds 3
    if (Test-Path $IpfsDesktopExe) { Log "  + IPFS Desktop $($asset.ver) -> $IpfsDesktopExe" 'OK' }
    else { Log "  + IPFS Desktop $($asset.ver) installed (tray icon appears at login)." 'OK' }
    return $asset.ver
}
function Start-IpfsDesktop {
    if (Test-ExternalKuboMode) { return $false }   # the PC's own kubo is used instead
    if (-not (Test-Path $IpfsDesktopExe)) { return $false }
    # Launch detached (separate console) so its logs don't spam our window.
    if (-not (Test-ProcRunning 'IPFS Desktop')) { Start-Process -FilePath 'cmd.exe' -ArgumentList "/c start `"`" `"$IpfsDesktopExe`"" -WindowStyle Hidden }
    return $true
}
# IPFS Desktop is a PER-USER install. The SYSTEM maintenance task's $env:LOCALAPPDATA
# points at SYSTEM's own profile, so $IpfsDesktopExe (built from it) can't see the
# user's copy. Search every user profile, and treat a running process as installed.
function Get-IpfsDesktopExe {
    if (Test-Path $IpfsDesktopExe) { return $IpfsDesktopExe }
    try {
        $hit = Get-ChildItem 'C:\Users\*\AppData\Local\Programs\IPFS Desktop\IPFS Desktop.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($hit) { return $hit.FullName }
    } catch {}
    return $null
}
function Test-IpfsDesktopInstalled {
    if (Test-ProcRunning 'IPFS Desktop') { return $true }
    return [bool](Get-IpfsDesktopExe)
}

# Asked once per run: the self-update, the tools, the node update and the pool all
# want it, and GitHub allows 60 unauthenticated API calls an hour.
$script:LatestTag = ''
function Get-DigiAssetLatestTag {
    if ($script:LatestTag) { return $script:LatestTag }
    try { $script:LatestTag = "$((Invoke-GitHubApi "https://api.github.com/repos/$Repo/releases/latest").tag_name)".Trim() } catch { return '' }
    return $script:LatestTag
}

# The release installed here: the newer of state\versions.json 'digiasset' and
# .installed-tag (the manual updaters wrote only the latter before 2.46).
function Get-InstalledDigiAssetTag {
    $file = ''
    try { if (Test-Path -LiteralPath $InstalledTagFile) { $file = "$(Get-Content -LiteralPath $InstalledTagFile -Raw)".Trim() } } catch {}
    return (Get-NewerTag (Read-State).digiasset $file)
}
# Record an installed release in both markers. .installed-tag is admin-only: anyone
# who could write it could claim a far-future release and stop every update.
function Set-InstalledDigiAssetTag([string]$tag) {
    if (-not $tag) { return }
    $s = Read-State; $s.digiasset = $tag; Write-State $s
    try {
        $t = Join-Path $Tmp 'installed-tag'
        [IO.File]::WriteAllText($t, "$tag`r`n", (New-Object Text.ASCIIEncoding))
        Install-LockedFile $t $InstalledTagFile
        Remove-Item -LiteralPath $t -Force -ErrorAction SilentlyContinue
    } catch { Log "  (could not write ${InstalledTagFile}: $($_.Exception.Message))" 'WARN' }
}
# Cheap sanity check that a downloaded file is a real Windows PE (starts with
# 'MZ') and a plausible size - not an HTML error page, an S3 404 body, or a
# truncated blob. (B-INST2)
function Test-PeImage($path) {
    try {
        if (-not (Test-Path $path)) { return $false }
        if ((Get-Item $path).Length -lt 65536) { return $false }
        $fs = [System.IO.File]::OpenRead($path)
        try { $b = New-Object byte[] 2; [void]$fs.Read($b, 0, 2) } finally { $fs.Dispose() }
        return ($b[0] -eq 0x4D -and $b[1] -eq 0x5A)   # 'M','Z'
    } catch { return $false }
}
# Fetch the release's SHA256SUMS and parse it into @{ filename = hash }.
# Returns $null when the release does not publish one (anything before win.133).
#
# Signed releases. SHA256SUMS lists every file in the release; SHA256SUMS.sig is
# an RSA-SHA256 signature over it by the release key ($ReleasePublicKey). So one
# check covers every file, and a hostile or tampered release - someone who can
# replace files on GitHub but does not hold the key - is refused.
#
# Files come from releases/download/<tag>/ for ONE tag, not releases/latest/,
# so the sums and the files can't come from two different releases.
#
# Rollback protection. Since 2.46 the signed SHA256SUMS names its own release on a
# "# release <tag>" line (sha256sum and older parsers skip # lines), and a release is
# only used when that line equals the tag it was fetched from - so a signed
# SHA256SUMS can't be re-published under another tag. One without the line is a
# release from before it existed, accepted only up to $LastUntaggedRelease. And no
# release older than the one installed is used at all.
#
# Returns @{ Tag; Base; Hashes } or $null; on $null, $script:ReleaseTrustError
# says why. Cached for the run, so several updaters share one download.
$script:ReleaseSums = $null
$script:ReleaseTrustError = ''
function Test-ReleaseSignature([string]$sumsPath, [string]$sigPath) {
    try {
        $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
        $rsa.PersistKeyInCsp = $false
        $rsa.FromXmlString($ReleasePublicKey)
        $sig = [Convert]::FromBase64String(([IO.File]::ReadAllText($sigPath)).Trim())
        return [bool]$rsa.VerifyData([IO.File]::ReadAllBytes($sumsPath), 'SHA256', $sig)
    } catch { return $false }
}
# Check SHA256SUMS bytes + signature text for release $tag. Verified and parsed from
# the SAME bytes, so nothing can change between the two. Returns @{ Error; Hashes;
# TagLine }: Error is '' when it may be used.
function Test-SignedSums([byte[]]$sumsBytes, [string]$sigText, [string]$tag) {
    $r = @{ Error = ''; Hashes = @{}; TagLine = '' }
    $ok = $false
    try {
        $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
        $rsa.PersistKeyInCsp = $false
        $rsa.FromXmlString($ReleasePublicKey)
        $ok = [bool]$rsa.VerifyData($sumsBytes, 'SHA256', [Convert]::FromBase64String($sigText.Trim()))
    } catch {}
    if (-not $ok) { $r.Error = 'its signature does NOT match the release key - it may have been tampered with'; return $r }
    foreach ($line in ([Text.Encoding]::UTF8.GetString($sumsBytes) -split "`r?`n")) {
        if (-not $r.TagLine -and $line -match '^#\s*release\s+(\S+)\s*$') { $r.TagLine = $Matches[1]; continue }
        # "<64 hex>  <filename>" - the sha256sum format, with one or two spaces.
        if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(\S.*?)\s*$') { $r.Hashes[$Matches[2]] = $Matches[1].ToLower() }
    }
    if ($r.TagLine) {
        if ($r.TagLine -ne $tag) { $r.Error = "its signed SHA256SUMS belongs to release $($r.TagLine), not $tag"; return $r }
    } else {
        $c = Compare-ReleaseTag $tag $LastUntaggedRelease
        if ($null -eq $c -or $c -gt 0) { $r.Error = "its signed SHA256SUMS has no '# release' line, which every release after $LastUntaggedRelease has"; return $r }
    }
    if ($r.Hashes.Count -eq 0) { $r.Error = 'its SHA256SUMS is empty' }
    return $r
}

function Get-ReleaseChecksums([string]$tag = '') {
    if (-not $tag) { $tag = Get-DigiAssetLatestTag }
    if (-not $tag) { $script:ReleaseTrustError = 'could not read the latest release tag from GitHub'; return $null }
    if ($script:ReleaseSums -and $script:ReleaseSums.Tag -eq $tag) { return $script:ReleaseSums }
    if (-not (ConvertTo-ReleaseTag $tag)) { $script:ReleaseTrustError = "'$tag' is not a release tag of this project (v<version>-win.<N>)"; return $null }
    $installed = Get-InstalledDigiAssetTag
    if ((Compare-ReleaseTag $tag $installed) -eq -1) {
        $script:ReleaseTrustError = "release $tag is older than the installed $installed - not going back to it"
        Log "  release $tag is OLDER than the installed $installed - nothing from it will be installed" 'WARN'
        return $null
    }
    $base = "https://github.com/$Repo/releases/download/$tag"
    Initialize-Tmp
    $tmp = Join-Path $Tmp 'SHA256SUMS'
    $sig = "$tmp.sig"
    Remove-Item $tmp, $sig -Force -ErrorAction SilentlyContinue
    if (-not (Get-File "$base/SHA256SUMS" $tmp)) { $script:ReleaseTrustError = "release $tag has no SHA256SUMS"; return $null }
    if (-not (Get-File "$base/SHA256SUMS.sig" $sig)) { $script:ReleaseTrustError = "release $tag is not signed (no SHA256SUMS.sig)"; return $null }
    $parsed = Test-SignedSums ([IO.File]::ReadAllBytes($tmp)) ([IO.File]::ReadAllText($sig)) $tag
    if ($parsed.Error) {
        $script:ReleaseTrustError = "release ${tag}: $($parsed.Error)"
        Log "  RELEASE CHECK FAILED for $tag ($($parsed.Error)) - nothing from it will be installed" 'ERROR'
        return $null
    }
    $map = $parsed.Hashes
    Log "  release $tag signature verified$(if ($parsed.TagLine) { ' (signed for this tag)' } else { ' (older release format, without a release line)' })" 'OK'
    $script:ReleaseSums = @{ Tag = $tag; Base = $base; Hashes = $map }
    return $script:ReleaseSums
}

# Verify one downloaded file against the signed checksums. Missing sums, a file
# not listed, or a mismatch all refuse: an unverified file is never installed.
function Test-ReleaseChecksum($sums, $name, $path) {
    if (-not $sums) { Log "  ($name not verified: $script:ReleaseTrustError)" 'ERROR'; return $false }
    if (-not $sums.Hashes.ContainsKey($name)) {
        Log "  ($name is not listed in the signed SHA256SUMS of $($sums.Tag) - not installed)" 'WARN'
        return $false
    }
    $got = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLower()
    if ($got -ne $sums.Hashes[$name]) {
        Log "  CHECKSUM MISMATCH on $name" 'ERROR'
        Log "    expected $($sums.Hashes[$name])" 'ERROR'
        Log "    got      $got" 'ERROR'
        return $false
    }
    Log "  $name checksum OK" 'OK'
    return $true
}

# Download one file of the signed release to $dest and verify it. $true only if
# it is there and matches; otherwise $dest is removed.
function Get-VerifiedReleaseFile($sums, [string]$name, [string]$dest) {
    if (-not $sums) { return $false }
    if (-not $sums.Hashes.ContainsKey($name)) { return $false }
    Remove-Item $dest -Force -ErrorAction SilentlyContinue
    if (-not (Get-File "$($sums.Base)/$name" $dest)) { return $false }
    if (-not (Test-ReleaseChecksum $sums $name $dest)) { Remove-Item $dest -Force -ErrorAction SilentlyContinue; return $false }
    return $true
}

# Ask the node to shut down over its own JSON-RPC (what `DigiAssetWindows-cli
# shutdown` sends): POST to 127.0.0.1:<rpcassetport, default 14024> with config.cfg's
# rpcuser/rpcpassword. Done here rather than by running the cli because the cli sits
# in the node folder, which the node's user can write to - SYSTEM must not run it.
# Returns what the node said (or why it could not be asked).
function Invoke-NodeShutdownRpc {
    $c = Read-Conf $NodeConfig
    if (-not $c['rpcuser']) { return 'no rpcuser in config.cfg' }
    $port = 14024; if ($c['rpcassetport']) { try { $port = [int]$c['rpcassetport'] } catch {} }
    $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes("$($c['rpcuser']):$($c['rpcpassword'])"))
    try {
        $r = Invoke-RestMethod -Uri "http://127.0.0.1:$port/" -Method Post -ContentType 'application/json' `
                -Headers @{ Authorization = "Basic $b64" } -TimeoutSec 60 `
                -Body '{"jsonrpc":"1.0","id":"stop","method":"shutdown","params":[]}'
        if ($r.error) { return "error: $($r.error.message)" }
        return "$($r.result)"
    } catch { return $_.Exception.Message }
}

# Stop the node the way ctrl-c does: the shutdown RPC finishes the current block and
# flushes chain.db. The node runs SQLite with journal_mode=MEMORY, so the old
# hard kill here could leave chain.db torn on every auto-update. Needs
# rpcallowshutdown (Update-NodeToolRpc adds it); falls back to a kill, loudly.
function Stop-NodeGracefully([int]$waitSec = 120) {
    if (-not (Test-ProcRunning 'DigiAssetWindows')) { return }
    $said = Invoke-NodeShutdownRpc
    for ($i = 0; $i -lt $waitSec -and (Test-ProcRunning 'DigiAssetWindows'); $i++) { Start-Sleep -Seconds 1 }
    if (Test-ProcRunning 'DigiAssetWindows') {
        Log "  node did not stop cleanly within ${waitSec}s (cli said: $(if ($said) { $said } else { 'nothing' })) - forcing it." 'WARN'
        Get-Process DigiAssetWindows -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    } else { Log '  node stopped cleanly.' 'OK' }
}

# Top up the rpcallow lines the bundled tools need ($NodeToolRpc) in an EXISTING
# config.cfg - per key, only when absent, so an explicit =0 stands. Runs from the
# maintenance task, so nodes installed before these defaults get them too. The
# node reads config.cfg at start, so they apply from its next (re)start.
function Update-NodeToolRpc {
    if (-not (Test-Path $NodeConfig)) { return }
    $existing = @(Get-Content $NodeConfig)
    $add = @($NodeToolRpc | Where-Object { -not ($existing -match "^\s*rpcallow$_\s*=") } | ForEach-Object { "rpcallow$_=1" })
    if ($add.Count -eq 0) { return }
    $out = $existing
    if ($out.Count -gt 0 -and "$($out[-1])".Trim() -ne '') { $out += '' }
    $out += '# Added by the maintenance task: RPCs the bundled tools need (monitor-node, clean shutdown).'
    $out += $add
    Set-Content -Path $NodeConfig -Value $out -Encoding ASCII
    Log "  config.cfg: added $($add -join ', ') - applies when the node next restarts." 'OK'
}

# Companion tools, staged FLAT into $DigiAssetDir from the signed release (they
# ship as release assets beside the exes). Refreshed on every maintenance run so
# existing nodes get fixes without a reinstall. A copy that already matches the
# signed hash is not downloaded again; a download must verify against the signed
# SHA256SUMS, parse, and not carry a lower $ScriptVersion than the installed copy.
$NodeTools = @('monitor-node.ps1','stop-node.ps1','update-node.ps1','update-binaries.ps1','memwatch.ps1')
function Get-ScriptVersionIn([string]$path, [string]$var) {
    try {
        $m = [regex]::Match([IO.File]::ReadAllText($path), '(?m)^\s*\$' + $var + '\s*=\s*''(\d+(?:\.\d+){1,3})''')
        if ($m.Success) { return [version]$m.Groups[1].Value }
    } catch {}
    return $null
}
function Get-Sha256Hex($file) { (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLower() }
function Update-NodeTools {
    $sums = Get-ReleaseChecksums
    if (-not $sums) { Log "  (node tools not refreshed: $script:ReleaseTrustError)" 'WARN'; return }
    foreach ($tool in $NodeTools) {
        try {
            $dest = Join-Path $DigiAssetDir $tool
            if (-not $sums.Hashes.ContainsKey($tool)) { continue }
            if ((Test-Path -LiteralPath $dest -PathType Leaf) -and ((Get-Sha256Hex $dest) -eq $sums.Hashes[$tool])) { Lock-AdminFile $dest; continue }
            $tmp = Join-Path $Tmp $tool
            if (-not (Get-VerifiedReleaseFile $sums $tool $tmp)) { continue }
            $perr = $null
            $null = [System.Management.Automation.Language.Parser]::ParseFile($tmp, [ref]$null, [ref]$perr)
            if ($perr -and $perr.Count -gt 0) { Log "  ($tool download did not parse - keeping the current copy)" 'WARN'; continue }
            $newV = Get-ScriptVersionIn $tmp 'ScriptVersion'; $curV = $null
            if (Test-Path -LiteralPath $dest) { $curV = Get-ScriptVersionIn $dest 'ScriptVersion' }
            if ($newV -and $curV -and $newV -lt $curV) { Log "  ($tool $newV in release $($sums.Tag) is older than the installed $curV - kept)" 'WARN'; continue }
            Install-LockedFile $tmp $dest
            Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
            Log "  + $tool updated" 'OK'
        } catch { Log "  ($tool refresh skipped: $($_.Exception.Message))" 'WARN' }
    }
}

function Install-DigiAsset([string]$tag = '') {
    $sums = Get-ReleaseChecksums $tag
    if (-not $sums) { throw "not installing DigiAsset: $script:ReleaseTrustError. The existing binaries are untouched." }
    Initialize-Tmp
    foreach ($f in 'DigiAssetWindows.exe','DigiAssetWindows-cli.exe') {
        $out = Join-Path $DigiAssetDir $f
        # Downloaded into the admin-only tmp folder and validated there BEFORE the
        # live exe is touched, so a truncated/failed download can never leave a
        # corrupt binary in place (B-INST2) - and nobody can swap the file between
        # the check and the install. It then moves into place with its locked ACL.
        $tmp = Join-Path $Tmp $f
        $wasRunning = ($f -eq 'DigiAssetWindows.exe') -and (Test-ProcRunning 'DigiAssetWindows')
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        if (-not (Get-File "$($sums.Base)/$f" $tmp)) {
            Remove-Item $tmp -Force -ErrorAction SilentlyContinue
            throw "could not download $f"
        }
        if (-not (Test-PeImage $tmp)) {
            Remove-Item $tmp -Force -ErrorAction SilentlyContinue
            throw "downloaded $f is not a valid Windows executable (corrupt or partial download) - keeping the existing binary"
        }
        # Checked BEFORE the live exe is touched, so a bad download can never replace
        # a working binary - the running one keeps going and the install stops here.
        if (-not (Test-ReleaseChecksum $sums $f $tmp)) {
            Remove-Item $tmp -Force -ErrorAction SilentlyContinue
            throw "$f failed its signed SHA256 check - refusing to install it. The existing binary is untouched. Re-run to download again; if it keeps failing, report it."
        }
        if ($wasRunning) { Stop-NodeGracefully; Start-Sleep 2 }
        if (Test-Path $out) { Copy-Item $out "$out.bak" -Force -ErrorAction SilentlyContinue }  # roll-back copy
        Install-LockedFile $tmp $out
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        if ((Get-Sha256Hex $out) -ne $sums.Hashes[$f]) {   # belt and braces: what is in place is what was signed
            if (Test-Path "$out.bak") { Copy-Item "$out.bak" $out -Force -ErrorAction SilentlyContinue }
            throw "$f in place does not match its signed checksum after the install - rolled back."
        }
        Log "  + $f" 'OK'
    }
    Install-WebAssets $sums
}
# The node serves a local web console on http://localhost:8090 (live node
# dashboard + searchable RPC reference). Its static files live in a web/ folder
# next to the exe; they ship as web.zip in the release. Non-fatal: an older
# release without web.zip simply leaves the previous web/ (or none) in place.
function Install-WebAssets($sums = $null) {
    if (-not $sums) { $sums = Get-ReleaseChecksums }
    Initialize-Tmp
    $zip = Join-Path $Tmp 'digiasset-web.zip'
    if (-not (Get-VerifiedReleaseFile $sums 'web.zip' $zip)) {
        Log '  (web console not updated: web.zip missing from the signed release or failed its check)' 'WARN'; return
    }
    # Unpacked in the admin-only tmp folder, then copied into web\ - itself made
    # admin-only first (Lock-AdminDir: no link in its place or inside it), so its old
    # contents can be cleared safely and the copy can't be aimed anywhere else.
    $stage = Join-Path $Tmp 'web-stage'
    try {
        if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
        Expand-Archive -Path $zip -DestinationPath $stage -Force   # zip has a top-level web\ folder
        $src = Join-Path $stage 'web'
        if (-not (Test-Path -LiteralPath (Join-Path $src 'index.html'))) { throw 'web.zip has no web\index.html' }
        $dest = Join-Path $DigiAssetDir 'web'
        if (-not (Lock-AdminDir $dest)) { throw "could not make $dest admin-only" }
        Get-ChildItem -LiteralPath $dest -Force -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
        Copy-Item -Path (Join-Path $src '*') -Destination $dest -Recurse -Force
        Log '  + web console (dashboard + RPC reference)' 'OK'
    } catch { Log "  web console update failed: $($_.Exception.Message)" 'WARN' }
    finally { Remove-Item $zip -Force -ErrorAction SilentlyContinue; if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue } }
}
# Keep the pool server binary in sync on a POOL box. Only touches things if
# DigiAssetPoolServer.exe is already deployed (i.e. this is a pool host). The
# pool + node ship in the SAME release, so this is called when a new release is
# detected. Stops the running pool, swaps the exe, and restarts it (headless is
# fine for a server) so the pool doesn't fall behind the node.
function Update-PoolServer([string]$tag = '') {
    if (-not (Test-Path $PoolExe)) { return }
    Log '  updating DigiAssetPoolServer.exe...' 'STEP'
    # Verified to a side file BEFORE the running pool is stopped, so a bad or
    # unsigned download never takes the pool down.
    Initialize-Tmp
    $new = Join-Path $Tmp 'DigiAssetPoolServer.exe'   # admin-only: verified where nobody else can swap it
    if (-not (Get-VerifiedReleaseFile (Get-ReleaseChecksums $tag) 'DigiAssetPoolServer.exe' $new) -or -not (Test-PeImage $new)) {
        Remove-Item $new -Force -ErrorAction SilentlyContinue
        Log "  pool server not updated: download failed its signed check ($script:ReleaseTrustError)." 'WARN'
        return
    }
    # The pool server runs from the node folder, which non-admin accounts can write
    # to (a planted DLL would load into it), so SYSTEM does not start it. A RUNNING
    # pool is therefore not swapped here - it would stay down until someone started
    # it again; update it with update-binaries.ps1 -IncludePool, which restarts it.
    if ((Test-IsSystem) -and (Test-ProcRunning 'DigiAssetPoolServer')) {
        Remove-Item -LiteralPath $new -Force -ErrorAction SilentlyContinue
        Log '  pool server is running - not replaced by the maintenance task (it would not be restarted). Run update-binaries.ps1 -IncludePool as administrator.' 'WARN'
        return
    }
    $wasRunning = Test-ProcRunning 'DigiAssetPoolServer'
    if ($wasRunning) {
        Get-Process DigiAssetPoolServer -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        for ($w = 0; $w -lt 20 -and (Test-ProcRunning 'DigiAssetPoolServer'); $w++) { Start-Sleep -Milliseconds 500 }
    }
    Copy-Item $PoolExe "$PoolExe.bak" -Force -ErrorAction SilentlyContinue
    Install-LockedFile $new $PoolExe
    Remove-Item -LiteralPath $new -Force -ErrorAction SilentlyContinue
    Add-ProgramAllowRule 'DigiAsset pool server' $PoolExe
    Log '  + DigiAssetPoolServer.exe updated.' 'OK'
    if ($wasRunning) { Start-Process -FilePath $PoolExe -WorkingDirectory $DigiAssetDir; Log '  pool server restarted.' 'OK' }   # never as SYSTEM (above)
}

function Start-Node {
    if (-not (Test-Path $NodeExe)) { return $false }
    Add-ProgramAllowRule 'DigiAsset node' $NodeExe
    # -WindowStyle Normal forces a VISIBLE console. Without it the node inherits
    # the hidden show-state of the logon task's hidden PowerShell, so its live
    # dashboard runs but never appears on the desktop.
    if (-not (Test-ProcRunning 'DigiAssetWindows')) { Start-Process -FilePath $NodeExe -WorkingDirectory $DigiAssetDir -WindowStyle Normal }
    return $true
}

# Opens the local web console (live node status dashboard) in the default browser
# once it is actually serving. The node was started earlier in the install, but
# its web thread needs a few seconds to bind the socket, so we poll the port for
# readiness first and don't open a dead tab. Port comes from config.cfg's webport
# (default 8090). Never fatal - a failure here just means the user opens it by hand.
function Open-WebConsole {
    $port = 8090
    try {
        if (Test-Path $NodeConfig) {
            $m = Select-String -Path $NodeConfig -Pattern '^\s*webport\s*=\s*(\d+)' -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($m) { $port = [int]$m.Matches[0].Groups[1].Value }
        }
    } catch {}
    $url = "http://localhost:$port"

    # Poll for the web server (up to ~20s) so the browser lands on a live page.
    $ready = $false
    for ($i = 0; $i -lt 40; $i++) {
        try {
            $c = New-Object Net.Sockets.TcpClient
            $iar = $c.BeginConnect('127.0.0.1', $port, $null, $null)
            if ($iar.AsyncWaitHandle.WaitOne(500) -and $c.Connected) { $ready = $true; $c.Close(); break }
            $c.Close()
        } catch {}
        Start-Sleep -Milliseconds 500
    }

    try {
        Start-Process $url
        if ($ready) { Log "  opened the node status page in your browser: $url" 'OK' }
        else        { Log "  opened $url - the web server is still starting, refresh if the page is not up yet." 'WARN' }
    } catch { Log "  could not auto-open the browser - open $url manually to see node status." 'WARN' }
}

# ---------------------------------------------------------------------------
#  Config writers
# ---------------------------------------------------------------------------
function Write-DigiByteConf {
    Ensure-Dir $DgbData
    Ensure-Dir $DigiByteDir   # digibyte.conf lives in C:\DigiByte (parent of Data)
    $cfg = Read-Conf $DgbConf
    $rpcUser = $cfg['rpcuser']; $rpcPass = $cfg['rpcpassword']

    # RAM-adaptive dbcache: 25% of physical RAM, capped at 8192 MB (the service-node
    # target), floor 512 - so it never OOMs a typical wallet + IPFS + node box.
    $ramMB = 4096; try { $ramMB = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB) } catch {}
    $dbcache = [Math]::Max(512, [Math]::Min(8192, [int]($ramMB * 0.25)))

    # Every setting this node needs to be a good public service node. Used to build
    # a fresh conf and to top up a pre-existing one (append-missing on re-run).
    # Base settings every node needs (required for DigiAsset + a good peer).
    # upnp/natpmp try to auto-forward the P2P port on the router.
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
    # OPTIONAL service indexes - only on a FULL (non-lean) node. Built during the
    # initial sync at no extra cost; they let this box serve light clients +
    # explorers. A -Lean node omits them to save disk + CPU.
    if (-not $script:LeanNode) {
        $required['coinstatsindex']       = '1'
        $required['blockfilterindex']     = 'basic'
        $required['peerblockfilters']     = '1'
        $required['peerbloomfilters']     = '1'
        $required['digidollarstatsindex'] = '1'
    }
    $addnodes = @('64.182.71.55:12024','64.182.71.56:12024')

    if (-not $rpcUser -or -not $rpcPass) {
        $rpcUser = 'digiasset'; $rpcPass = New-Password 32
        # Optional service-index block - full node only.
        $svcBlock = ''
        if (-not $script:LeanNode) {
            $svcBlock = @"

# --- Extra service indexes (FULL node) ---------------------------------------
# Serve light clients + explorers. Built during initial sync at no extra cost.
# A -Lean node omits these to save disk + CPU.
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
# DigiByte Core $levelLabel Node Configuration  (written by DigiAsset for Windows)
#   - Helps the network: inbound peers, tx relay, full historical blocks + indexes
#   - upnp/natpmp try to auto-forward P2P 12024 on your router.
#   - Do NOT expose RPC 14022 to the public internet.
# Target: DigiByte Core v9.26.x mainnet
###############################################################################

# --- Node mode ---------------------------------------------------------------
server=1
listen=1
discover=1
dnsseed=1
port=12024
deprecatedrpc=addresses
# Try to auto-open the P2P port on the router (UPnP / NAT-PMP).
upnp=1
natpmp=1

# --- Full archival node ------------------------------------------------------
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
# Wallet ENABLED (disablewallet=0): the DigiAsset node needs a payout address and
# the installer offers to encrypt a wallet. Set to 1 only if you will NOT
# receive payouts on this box.
disablewallet=0

# --- DigiDollar --------------------------------------------------------------
digidollar=1
$svcBlock
# --- RPC (LOCAL ONLY - never port-forward 14022) -----------------------------
# The DigiAsset node + pool authenticate with these credentials (also copied into
# config.cfg / pool.cfg). Keep them in sync across all three files.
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
        # Existing conf: top up any required setting / addnode it is missing.
        $raw = (Get-Content $DgbConf -Raw); $added = @()
        foreach ($k in $required.Keys) {
            if (-not $cfg.ContainsKey($k)) { Add-Content -Path $DgbConf -Value ("$k=" + $required[$k]) -Encoding ASCII; $added += $k }
        }
        foreach ($ip in $addnodes) {
            if ($raw -notmatch [regex]::Escape("addnode=$ip")) { Add-Content -Path $DgbConf -Value "addnode=$ip" -Encoding ASCII; $added += "addnode=$ip" }
        }
        if ($added.Count -gt 0) { Log ("  topped up digibyte.conf (added: {0})" -f ($added -join ', ')) }
        else { Log '  digibyte.conf already complete - leaving it.' }
    }
    return @{ user = $rpcUser; pass = (Read-Conf $DgbConf)['rpcpassword'] }
}

# Node RPC methods the operator tools rely on. With no rpcallow lines at all the
# node forbids EVERY method, so monitor-node.ps1 couldn't read sync state and
# make-snapshot.ps1's `cli shutdown` was refused - the node then "did not shut down
# cleanly" and the snapshot aborted. Read-only health calls plus shutdown only; the
# RPC listens on 127.0.0.1 and still needs rpcuser/rpcpassword.
$NodeToolRpc = @('version','syncstate','getnodestats','getipfscount','shutdown')

# Make config.cfg's DigiByte RPC port + login match digibyte.conf. They were written
# once at install, so an existing digibyte.conf with its own rpcport (or a login
# changed by hand) left the node talking to the wrong port or with the wrong password.
function Sync-NodeRpcConfig {
    if (-not (Test-Path $NodeConfig) -or -not (Test-Path $DgbConf)) { return }
    $c = Read-Conf $DgbConf
    if (-not ($c['rpcuser'] -and $c['rpcpassword'])) { return }
    $n = Read-Conf $NodeConfig
    $want = [ordered]@{ rpcport = "$(Get-DgbRpcPort)"; rpcuser = $c['rpcuser']; rpcpassword = $c['rpcpassword'] }
    foreach ($k in $want.Keys) {
        if ($n[$k] -ne $want[$k]) {
            Set-ConfKey $NodeConfig $k $want[$k] | Out-Null
            Log "  config.cfg $k now matches digibyte.conf" 'OK'
        }
    }
}

function Write-NodeConfig($rpc) {
    Ensure-Dir $DigiAssetDir
    if (Test-Path $NodeConfig) {
        # Repair in place - preserve the file (and its comments), but actually apply
        # a changed payout address. Re-running the installer with a new address MUST
        # update psp1payout (what the pool pays) + psp0payout; the old code only
        # appended missing keys, so a re-run silently kept paying the old address.
        $existing = Get-Content $NodeConfig
        $changed = $false
        if ($PayoutAddress) {
            # foreach STATEMENT (same scope) so $changed actually updates - a
            # ForEach-Object block would set it in a child scope only.
            $rebuilt = @()
            foreach ($ln in $existing) {
                if ($ln -match '^\s*psp2payout\s*=(.*)$') {
                    if ($Matches[1].Trim() -ne $PayoutAddress) { $ln = "psp2payout=$PayoutAddress"; $changed = $true }
                } elseif ($ln -match '^\s*psp1payout\s*=(.*)$') {
                    if ($Matches[1].Trim() -ne $PayoutAddress) { $ln = "psp1payout=$PayoutAddress"; $changed = $true }
                } elseif ($ln -match '^\s*psp0payout\s*=(.*)$') {
                    if ($Matches[1].Trim() -ne $PayoutAddress) { $ln = "psp0payout=$PayoutAddress"; $changed = $true }
                }
                $rebuilt += $ln
            }
            $existing = $rebuilt
        }
        # Top up any missing keys an older/partial config lacks.
        $add = @()
        if ($PayoutAddress -and -not ($existing -match '^\s*psp0payout\s*=')) { $add += @('psp0subscribe=1',"psp0payout=$PayoutAddress") }
        # Only top up the pool payout for a config that has NEITHER psp1 nor psp2
        # payout (a broken/partial config) - and add psp2 (DigiStamp), not the
        # deprecated psp1. Crucially do NOT re-add psp1subscribe=1: a fresh install
        # writes psp1subscribe=0 with no psp1payout, and a bare `-not psp1payout`
        # top-up would re-enable psp1 on every re-run -> double-registration.
        if ($PayoutAddress -and -not ($existing -match '^\s*psp2payout\s*=') -and -not ($existing -match '^\s*psp1payout\s*=')) { $add += @('psp2subscribe=1',"psp2payout=$PayoutAddress",'psp1subscribe=0') }
        if (-not ($existing -match '^\s*verifydatabasewrite\s*=')) { $add += 'verifydatabasewrite=0' }   # fast path
        # DigiDollar indexing (win.124+). Only added when the key is ABSENT, so an
        # operator who deliberately set trackdigidollar=0 is never overridden on a
        # re-run. The node itself also persists this key on first start; writing it
        # here makes the intent explicit and documented in the file.
        if (-not ($existing -match '^\s*trackdigidollar\s*=')) { $add += 'trackdigidollar=1' }
        # Per key and only when absent, so an explicit rpcallow<method>=0 is respected.
        foreach ($m in $NodeToolRpc) { if (-not ($existing -match "^\s*rpcallow$m\s*=")) { $add += "rpcallow$m=1" } }
        if ($changed -or $add.Count -gt 0) {
            $out = @($existing)
            if ($add.Count -gt 0) {
                # Newline guard: never concatenate onto a hand-edited last line.
                if ($out.Count -gt 0 -and "$($out[-1])".Trim() -ne '') { $out += '' }
                $out += $add
            }
            Set-Content -Path $NodeConfig -Value $out -Encoding ASCII
            if ($changed)        { Log "  config.cfg: payout address updated to $PayoutAddress (node will re-register with the pool)." 'OK' }
            if ($add.Count -gt 0) { Log "  config.cfg: added missing settings: $(($add | Where-Object { $_ -notmatch 'payout=' }) -join ', ')" 'OK' }
        } else {
            Log '  config.cfg already up to date - leaving it untouched.'
        }
        return
    }
    # Resolve-PayoutAddress is best-effort, so the address CAN still be empty here.
    # Write a commented placeholder rather than a bare "psp2payout=" - an empty value
    # is a malformed setting the node would have to interpret, while a comment leaves
    # config.cfg valid and the maintenance run fills it in later.
    $payout2Line = if ($PayoutAddress) { "psp2payout=$PayoutAddress" }
                   else { '#psp2payout=      # NOT SET yet - this node hosts but is NOT paid until it is' }
    $payout0Line = if ($PayoutAddress) { "psp0payout=$PayoutAddress" } else { '#psp0payout=' }

    # NOTE: the comment lines below are written INTO config.cfg (the node's config
    # parser keeps lines starting with # and preserves them on write-back). Keep
    # them ASCII and apostrophe-free to stay valid in this single-quoted array.
    $lines = @(
        '# =============================================================================',
        '# DigiAsset for Windows - node configuration (config.cfg)',
        '#   Written by setup-digiasset.ps1. Safe to edit by hand in Notepad (only you and',
        '#   Administrators can open it - it holds the RPC password). Lines starting with',
        '#   # are comments. Restart the node (DigiAssetWindows.exe) after any change.',
        '# =============================================================================',
        '',
        '# --- DigiByte Core RPC (how this node reads the blockchain) -------------------',
        '#   The node talks to DigiByte Core on THIS machine with these credentials.',
        '#   They MUST match rpcuser / rpcpassword / rpcport in C:\DigiByte\digibyte.conf.',
        '#   Local only - never port-forward 14022 to the internet.',
        "rpcbind=127.0.0.1",
        "rpcport=$(Get-DgbRpcPort)",
        "rpcuser=$($rpc.user)",
        "rpcpassword=$($rpc.pass)",
        '',
        '# --- IPFS (where DigiAsset files are stored) ----------------------------------',
        '#   Local IPFS/Kubo HTTP API the node uses to pin and serve asset content.',
        'ipfspath=http://127.0.0.1:5001/api/v0/',
        '',
        '# --- The pool this node joins (psp2 = DigiStamp Pool) ------------------------',
        '#   psp2server = the pool your node registers with and hosts files for.',
        '#   IMPORTANT: on a REMOTE node this must be the pool PUBLIC https address',
        '#   (e.g. https://pool.digistamp.co). Do NOT use http://127.0.0.1:14028 - that',
        '#   only works ON the pool server itself; on a node it shows "Pool unreachable".',
        "psp2server=$PoolServer",
        'psp2subscribe=1',
        '#   psp2payout = the DGB address the pool pays your hosting earnings to.',
        $payout2Line,
        '#   psp2secret is auto-generated on first run (this node identity). Never copy',
        '#   it from another node - each node must have its own unique secret.',
        '#   Pool 1 (legacy MCTrivia PSP) is deprecated; kept OFF so this node does not',
        '#   double-register on the same server (psp1 and psp2 share pool.digistamp.co).',
        'psp1subscribe=0',
        '',
        '# --- Local pool (psp0) - your own private pin list ---------------------------',
        '#   Pool 0 is your own local pin list; pool 2 (above) is the pool you join.',
        'psp0subscribe=1',
        $payout0Line,
        '',
        '# --- Sync / storage tuning ---------------------------------------------------',
        '#   verifydatabasewrite=0 -> fast initial sync (relaxed durability only during',
        '#     catch-up; safe because chain.db can be rebuilt; durable once synced).',
        '#   storenonassetutxo=0   -> smaller, faster database (recommended).',
        '#   pruneage=5760         -> keep ~1 day of prunable history.',
        '#   pipelinesync=0        -> experimental sync speedup, off by default.',
        'verifydatabasewrite=0',
        'storenonassetutxo=0',
        'pruneage=5760',
        'pipelinesync=0',
        '',
        '# --- DigiDollar ---------------------------------------------------------------',
        '#   trackdigidollar=1 indexes DigiDollar balances, collateral vaults and the',
        '#     oracle DGB/USD price, and powers getdigidollarinfo / digidollarstats plus',
        '#     the digidollar fields on getaddressholdings and getwalletbalances.',
        '#   DigiDollar activated at block 23,869,440. The FIRST start after enabling it',
        '#     on an already-synced node rewinds to that height and re-scans forward,',
        '#     which takes a while - that is expected, not a fault.',
        '#   Set to 0 to skip all of it. Turning it off and back on forces a fresh',
        '#     rewind: a gap in DigiDollar history cannot be filled in by later blocks.',
        'trackdigidollar=1',
        '',
        '# --- This node''s own RPC (port 14024, local only) -----------------------------',
        '#   With no rpcallow lines the node refuses every method. These let the bundled',
        '#   tools work: monitor-node.ps1 (sync state, IPFS backlog) and a clean',
        '#   `DigiAssetWindows-cli shutdown` (used by the snapshot scripts).',
        '#   rpcallow*=1 would allow everything, including wallet sends - not recommended.'
    ) + ($NodeToolRpc | ForEach-Object { "rpcallow$_=1" })
    Set-Content -Path $NodeConfig -Value $lines -Encoding ASCII
    Log "  + config.cfg (documented; pool=$PoolServer, payout=$PayoutAddress)" 'OK'
}

# Keep the local copy of THIS script current so the maintenance task always
# runs the newest logic. Returns $true if it changed. The new copy comes from the
# signed release (setup-digiasset.ps1 is a release asset), not from master: this
# file runs as SYSTEM, so it gets the same signature check as the exes. A script
# fix therefore reaches nodes with the next release, not with a push to master.
#
# The tasks run the admin-only copy ($SysScript, see Lock-AdminDir); the handy copy
# in the node folder is kept identical. Neither is replaced by a release whose script
# carries a LOWER $SCRIPT_VERSION than this one (and Get-ReleaseChecksums already
# refuses a release older than the installed one). A copy that already matches the
# signed hash is not downloaded again. On the first 2.46 run this is what creates
# the admin-only copy - only ever from the signed release, never from the copy in the
# node folder that is running now - and then points the tasks at it.
function Update-SelfScript {
    $changed = $false
    try {
        $sums = Get-ReleaseChecksums
        if (-not $sums) { Log "  (self-update skipped: $script:ReleaseTrustError)" 'WARN'; return $false }
        $want = $sums.Hashes['setup-digiasset.ps1']
        if (-not $want) { Log "  (self-update skipped: setup-digiasset.ps1 is not in release $($sums.Tag))" 'WARN'; return $false }
        $tmp = Join-Path $Tmp 'setup-latest.ps1'
        $src = $null
        if ((Test-Path -LiteralPath $SysScript -PathType Leaf) -and ((Get-Sha256Hex $SysScript) -eq $want)) {
            $src = $SysScript   # current already: nothing to download
        } elseif (Get-VerifiedReleaseFile $sums 'setup-digiasset.ps1' $tmp) {
            # Only adopt the new copy if it actually PARSES - never overwrite a
            # working maintenance script with a truncated or corrupt download.
            $perr = $null
            $null = [System.Management.Automation.Language.Parser]::ParseFile($tmp, [ref]$null, [ref]$perr)
            if ($perr -and $perr.Count -gt 0) { Log '  (self-update skipped: downloaded script did not parse)' 'WARN'; return $false }
            $newV = Get-ScriptVersionIn $tmp 'SCRIPT_VERSION'
            if (-not $newV -or $newV -lt [version]$SCRIPT_VERSION) {
                Log "  (self-update skipped: release $($sums.Tag) carries setup $newV, older than this $SCRIPT_VERSION)" 'WARN'
                Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
                return $false
            }
            Install-LockedFile $tmp $SysScript
            $changed = $true
            $src = $SysScript
        }
        if ($src) {
            if (-not (Test-Path -LiteralPath $InstalledScript) -or (Get-Sha256Hex $InstalledScript) -ne $want) {
                Install-LockedFile $src $InstalledScript; $changed = $true
            }
            Repair-TaskScriptPaths
        }
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        if ($changed) { Log "  maintenance script self-updated (release $($sums.Tag))." 'OK' }
    } catch { Log "  (self-update skipped: $($_.Exception.Message))" 'WARN' }
    return $changed
}

# --- Fast-sync snapshots ----------------------------------------------------
# Download a .tar.gz snapshot, verify its SHA256, and extract into $destDir.
# Resumable (BITS) with an Invoke-WebRequest fallback. Returns $true on success.
# Download with a BITS job: live %/speed/ETA, auto-resumes dropped connections
# (and resumes an in-progress job if the installer is re-run). Falls back to a
# plain download if BITS is unavailable. Returns $true on success.
function Get-DownloadWithProgress($url, $dest, $label) {
    $ProgressPreference = 'Continue'   # local: this function draws its own bar (script default is silent)
    Import-Module BitsTransfer -ErrorAction SilentlyContinue
    if (Get-Command Start-BitsTransfer -ErrorAction SilentlyContinue) {
        $name = 'DigiAssetSnapshot'
        try {
            $job = Get-BitsTransfer -Name $name -ErrorAction SilentlyContinue | Where-Object { $_.FileList.RemoteName -eq $url } | Select-Object -First 1
            if (-not $job) {
                Get-BitsTransfer -Name $name -ErrorAction SilentlyContinue | Remove-BitsTransfer -ErrorAction SilentlyContinue
                $job = Start-BitsTransfer -Source $url -Destination $dest -DisplayName $name -Asynchronous -Priority Foreground -ErrorAction Stop
            } else { Log "  resuming an in-progress download..." }
            $lastBytes = 0; $lastTime = Get-Date; $lastLogPct = -10
            while ($job.JobState -in 'Connecting','Transferring','Queued','TransientError') {
                if ($job.JobState -eq 'TransientError') { try { $job | Resume-BitsTransfer -Asynchronous -ErrorAction SilentlyContinue } catch {} }
                $bt = $job.BytesTransferred; $tot = $job.BytesTotal; $now = Get-Date
                $secs = ($now - $lastTime).TotalSeconds
                $spd = if ($secs -ge 1) { ($bt - $lastBytes) / $secs } else { $null }
                if ($spd -ne $null) { $lastBytes = $bt; $lastTime = $now }
                if ($tot -gt 0) {
                    $pct = [int](($bt / $tot) * 100)
                    $eta = if ($spd -and $spd -gt 0) { [TimeSpan]::FromSeconds([int](($tot - $bt) / $spd)).ToString() } else { '--:--:--' }
                    Write-Progress -Activity "Downloading $label snapshot" -PercentComplete $pct `
                        -Status ("{0:N1} / {1:N1} GB   {2}%   {3:N1} MB/s   ETA {4}" -f ($bt/1GB),($tot/1GB),$pct,(($(if($spd){$spd}else{0}))/1MB),$eta)
                    if ($pct -ge $lastLogPct + 10) { Log ("  ...download {0}% ({1:N1}/{2:N1} GB)" -f $pct,($bt/1GB),($tot/1GB)); $lastLogPct = $pct }
                }
                Start-Sleep -Seconds 2
            }
            Write-Progress -Activity "Downloading $label snapshot" -Completed
            if ($job.JobState -eq 'Transferred') { Complete-BitsTransfer -BitsJob $job; return $true }
            Log "  download ended in state '$($job.JobState)'." 'WARN'; $job | Remove-BitsTransfer -ErrorAction SilentlyContinue; return $false
        } catch { Log "  (BITS unavailable: $($_.Exception.Message)) - falling back." 'WARN' }
    }
    $ProgressPreference = 'SilentlyContinue'   # IWR's own bar slows a 37 GB download to a crawl
    try { Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing -TimeoutSec 0; return (Test-Path $dest) } catch { return $false }
}

# Extract with a "still working" heartbeat, since tar shows nothing for minutes
# on a huge archive and the heavy disk I/O can look like a freeze.
function Expand-WithProgress($archive, $destDir, $label) {
    $ProgressPreference = 'Continue'   # local: this function draws its own bar (script default is silent)
    # DriveInfo.AvailableFreeSpace does a live syscall every read; Get-PSDrive's
    # .Free is cached and jitters (would show negative deltas mid-extract).
    $drive = (Split-Path $destDir -Qualifier).TrimEnd(':')
    $di = try { New-Object System.IO.DriveInfo $drive } catch { $null }
    $freeBefore = if ($di) { $di.AvailableFreeSpace } else { 0 }
    Log "  extracting $label - heavy disk activity for several minutes; this is NORMAL, not frozen." 'WARN'
    # Unpack into a staging folder beside the destination and move the result into place
    # only when tar succeeds. Extracting straight into $destDir left a half-written
    # blocks\ after a failed or interrupted extract, and a re-run then saw blocks\, skipped
    # the restore and started DigiByte on a damaged chain. Same drive, so the move is a rename.
    $stage = Join-Path (Split-Path $destDir -Parent) ((Split-Path $destDir -Leaf) + '.extracting')
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue }
    Ensure-Dir $stage
    # Windows' own bsdtar, not whatever tar.exe is first on PATH (Git's GNU tar reads
    # "C:\..." as a remote host). One argument string with each path quoted: PowerShell
    # 5.1 joins an -ArgumentList array with bare spaces, so a profile path with a space
    # ("C:\Users\John Smith\...") split in two and the extract failed after a 37 GB download.
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    $p = Start-Process -FilePath $tar -ArgumentList "-xzf `"$archive`" -C `"$stage`"" -PassThru -WindowStyle Hidden
    $t0 = Get-Date
    while (-not $p.HasExited) {
        Start-Sleep -Seconds 5
        $written = 0; if ($di) { try { $written = [math]::Max(0, $freeBefore - $di.AvailableFreeSpace) } catch {} }
        Write-Progress -Activity "Extracting $label snapshot" -Status ("~{0:N1} GB written   elapsed {1}   (working, please wait...)" -f ($written/1GB), (((Get-Date)-$t0).ToString('hh\:mm\:ss')))
    }
    Write-Progress -Activity "Extracting $label snapshot" -Completed
    if ($p.ExitCode -ne 0) {
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
        return $false
    }
    try {
        Ensure-Dir $destDir
        foreach ($item in @(Get-ChildItem -LiteralPath $stage -Force)) {
            $target = Join-Path $destDir $item.Name
            Move-Item -LiteralPath $item.FullName -Destination $target -Force
            # A move keeps the permissions inherited at the staging folder - beside
            # the data folder, where the node's user has no write access since 2.46.
            # Take the destination's, or DigiByte-Qt (run as that user) can't write
            # its own blocks.
            if (Test-Admin) { icacls $target /reset /T /Q 2>&1 | Out-Null }
        }
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
        return $true
    } catch {
        Log "  could not move the extracted $label into place: $($_.Exception.Message)" 'WARN'
        return $false
    }
}

# Free space needed before a snapshot download: the archive itself in $Tmp, plus
# roughly 1.5x its size once unpacked at the destination (the same ~2.5x total that
# install-digibyte.ps1 checks). Returns '' when it fits, else the reason to skip.
function Test-SnapshotSpace([int64]$sizeBytes, [string]$destDir) {
    if ($sizeBytes -le 0) { return '' }
    $need = @{}
    foreach ($pair in @(@($Tmp, [double]$sizeBytes), @($destDir, [double]$sizeBytes * 1.5))) {
        $d = (Split-Path $pair[0] -Qualifier).TrimEnd(':').ToUpper()
        if (-not $need.ContainsKey($d)) { $need[$d] = 0.0 }
        $need[$d] += $pair[1]
    }
    foreach ($d in $need.Keys) {
        $free = 0.0
        try { $free = [double](New-Object System.IO.DriveInfo $d).AvailableFreeSpace } catch { continue }
        if ($free -lt $need[$d]) {
            return ("needs about {0:N0} GB free on drive {1}, and only {2:N0} GB is free" -f ($need[$d] / 1GB), $d, ($free / 1GB))
        }
    }
    return ''
}

function Get-Snapshot($url, $sha, $destDir, $label, [int64]$sizeBytes = 0) {
    $short = Test-SnapshotSpace $sizeBytes $destDir
    if ($short) {
        Log ("  skipping the $label snapshot ({0:N1} GB): it $short. Syncing normally instead (slower, but it works)." -f ($sizeBytes / 1GB)) 'WARN'
        return $false
    }
    if ($sizeBytes -gt 0) { Log ("  $label snapshot is {0:N1} GB - disk space checked, OK." -f ($sizeBytes / 1GB)) }
    $tmp = Join-Path $Tmp (Split-Path $url -Leaf)
    if (Test-Path $tmp) { Remove-Item $tmp -Force -ErrorAction SilentlyContinue }
    Log "  downloading $label snapshot (large; resumable - safe to leave running)..." 'STEP'
    if (-not (Get-DownloadWithProgress $url $tmp $label)) { Log "  $label download failed - will sync normally." 'WARN'; return $false }
    Log "  verifying $label checksum (reads the whole file, ~a minute)..."
    $h = (Get-FileHash $tmp -Algorithm SHA256).Hash.ToLower()
    if ($h -ne ("$sha").ToLower()) { Remove-Item $tmp -Force -ErrorAction SilentlyContinue; Log "  $label checksum MISMATCH - discarding (will sync normally)." 'WARN'; return $false }
    Log "  checksum OK." 'OK'
    Ensure-Dir $destDir
    $ok = Expand-WithProgress $tmp $destDir $label
    Remove-Item $tmp -Force -ErrorAction SilentlyContinue
    if (-not $ok) { Log "  $label snapshot extract failed - will sync normally." 'WARN'; return $false }
    return $true
}

# On a FRESH install, restore the DigiByte blockchain + chain.db from the snapshot
# manifest so the node skips the multi-day sync. Only touches things not already
# present; any failure (unreachable/checksum/extract) falls back to a normal sync.
function Restore-Snapshot {
    $url = if ($SnapshotUrl) { $SnapshotUrl } else { $DefaultSnapshotUrl }
    if (-not $url) { return }
    if (-not (Test-Path (Join-Path $env:SystemRoot 'System32\tar.exe'))) { Log '  fast-sync needs tar (Win10 1803+); syncing normally.' 'WARN'; return }
    Log 'Fast-sync: fetching snapshot manifest...' 'STEP'
    # Parse defensively: R2/other hosts may serve .json as octet-stream, in which
    # case Invoke-RestMethod would hand back raw text instead of an object. Fetch
    # the text, strip any UTF-8 BOM, and ConvertFrom-Json ourselves.
    $m = $null
    try {
        $resp = Invoke-WebRequest -Uri $url -UseBasicParsing -TimeoutSec 30
        $txt = $resp.Content
        if ($txt -is [byte[]]) { $txt = [System.Text.Encoding]::UTF8.GetString($txt) }
        # Strip a UTF-8 BOM whether it decoded as U+FEFF or as mojibake bytes (Ã¯Â»Â¿).
        $txt = $txt.TrimStart([char]0xFEFF, [char]0xEF, [char]0xBB, [char]0xBF)
        $m = $txt | ConvertFrom-Json
    } catch { Log '  snapshot manifest unreachable/invalid - syncing normally.' 'WARN'; return }
    if (-not $m -or -not $m.baseUrl) { Log '  snapshot manifest has no baseUrl - syncing normally.' 'WARN'; return }
    # Defensive: an older/corrupt manifest could carry digibyte/chaindb as a STRING
    # (a stringified JSON blob, sometimes BOM-prefixed) instead of a nested object -
    # re-parse so a bad manifest doesn't break fast-sync.
    foreach ($k in 'digibyte','chaindb') {
        if ($m.$k -is [string]) {
            try { $m.$k = (($m.$k).TrimStart([char]0xFEFF, [char]0xEF, [char]0xBB, [char]0xBF) | ConvertFrom-Json) } catch {}
        }
    }
    $base = ("$($m.baseUrl)").TrimEnd('/')
    if ($m.digibyte -and -not (Test-Path (Join-Path $DgbData 'blocks'))) {
        Ensure-Dir $DgbData
        if (Get-Snapshot "$base/$($m.digibyte.file)" $m.digibyte.sha256 $DgbData 'DigiByte blockchain' ([int64]$m.digibyte.sizeBytes)) {
            Log "  + DigiByte blockchain restored (height $($m.digibyte.height))." 'OK'
        }
    } elseif ($m.digibyte) { Log '  DigiByte data already present - not restoring.' }
    if ($m.chaindb -and -not (Test-Path (Join-Path $DigiAssetDir 'chain.db'))) {
        Ensure-Dir $DigiAssetDir
        if (Get-Snapshot "$base/$($m.chaindb.file)" $m.chaindb.sha256 $DigiAssetDir 'DigiAsset chain.db' ([int64]$m.chaindb.sizeBytes)) {
            Log '  + chain.db restored.' 'OK'
        }
    }
}

# ---------------------------------------------------------------------------
#  EXISTING DIGIBYTE / IPFS  (use what is already on the PC instead of
#  installing a second copy beside it)
# ---------------------------------------------------------------------------
# What this covers, and why:
#   - DigiByte Core installed by its own installer (usually C:\Program Files\DigiByte):
#     if it is new enough it is used as-is; otherwise ours goes to $DigiByteDir and the
#     old copy is left alone.
#   - An existing blockchain + wallet (usually %APPDATA%\DigiByte): used in place, so
#     there is no multi-day re-download and the wallet stays where its owner expects
#     it. Without this, DigiByte-Qt was pointed at a new empty folder and the wallet
#     seemed to vanish. A PRUNED chain can't serve DigiAssets, so it is not used.
#   - Its RPC login is carried over, so DigiByte, config.cfg and this script agree.
#   - A standalone kubo (ipfs.exe or a Windows service, not IPFS Desktop): used as-is.
#     IPFS Desktop is not installed beside it (two kubos fight over ports 4001/5001),
#     and this script never shuts it down or kills it.

function Get-FileVersionString([string]$exe) {
    try {
        $vi = (Get-Item -LiteralPath $exe -ErrorAction Stop).VersionInfo
        foreach ($s in @($vi.ProductVersion, $vi.FileVersion)) { if ($s -match '(\d+\.\d+\.\d+)') { return $Matches[1] } }
    } catch {}
    return ''
}

# DigiByte installs and data folders on this PC that are NOT this script's own.
function Find-ExistingDigiByte {
    $exes = @()
    foreach ($p in @(Get-Process digibyted, digibyte-qt -ErrorAction SilentlyContinue)) { try { if ($p.Path) { $exes += $p.Path } } catch {} }
    foreach ($root in 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall', 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall') {
        foreach ($k in @(Get-ChildItem $root -ErrorAction SilentlyContinue)) {
            $p = Get-ItemProperty $k.PSPath -ErrorAction SilentlyContinue
            if ($p -and $p.DisplayName -match '^DigiByte' -and $p.InstallLocation) {
                $exes += (Join-Path $p.InstallLocation 'daemon\digibyted.exe'); $exes += (Join-Path $p.InstallLocation 'digibyte-qt.exe')
            }
        }
    }
    foreach ($d in @("$env:ProgramFiles\DigiByte", "${env:ProgramFiles(x86)}\DigiByte")) {
        $exes += (Join-Path $d 'daemon\digibyted.exe'); $exes += (Join-Path $d 'digibyte-qt.exe')
    }
    $daemon = $null; $qt = $null
    $ours = $DigiByteDir.TrimEnd('\') + '\'
    foreach ($e in @($exes | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique)) {
        if ($e.StartsWith($ours, [StringComparison]::OrdinalIgnoreCase)) { continue }
        $leaf = Split-Path $e -Leaf
        if (-not $daemon -and $leaf -ieq 'digibyted.exe') { $daemon = $e }
        if (-not $qt -and $leaf -ieq 'digibyte-qt.exe') { $qt = $e }
    }
    if ($qt -and -not $daemon) { $c = Join-Path (Split-Path $qt) 'daemon\digibyted.exe'; if (Test-Path $c) { $daemon = $c } }
    $ver = if ($daemon) { Get-FileVersionString $daemon } elseif ($qt) { Get-FileVersionString $qt } else { '' }
    # The maintenance task restarts an adopted digibyted.exe as SYSTEM, so adopt only
    # an install that nobody but administrators can change (a Program Files install
    # is; a copy unpacked into a user's Downloads or C:\ folder is not).
    $unsafe = ''
    foreach ($e in @($daemon, $qt) | Where-Object { $_ }) {
        if (-not (Test-ExeAdminOnly $e)) { $unsafe = "$e (or its folder) can be changed by accounts other than administrators"; break }
    }

    $dirs = @()
    foreach ($h in @(Get-ChildItem Registry::HKEY_USERS -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^S-1-5-21-[\d-]+$' })) {
        try { $v = (Get-ItemProperty "Registry::$($h.Name)\Software\DigiByte\DigiByte-Qt" -ErrorAction Stop).strDataDir; if ($v) { $dirs += $v } } catch {}
    }
    foreach ($u in @(Get-ChildItem (Join-Path $env:SystemDrive 'Users') -Directory -ErrorAction SilentlyContinue)) {
        $dirs += (Join-Path $u.FullName 'AppData\Roaming\DigiByte')
    }
    $data = @()
    foreach ($d in @($dirs | Where-Object { $_ } | ForEach-Object { $_.TrimEnd('\') } | Select-Object -Unique)) {
        if ($d -ieq $DgbData.TrimEnd('\')) { continue }
        if (-not (Test-Path (Join-Path $d 'blocks'))) { continue }
        $conf = Read-Conf (Join-Path $d 'digibyte.conf')
        $pruned = $false; try { $pruned = ([int]$conf['prune']) -gt 0 } catch {}
        $wallets = (Test-Path (Join-Path $d 'wallets')) -or (Test-Path (Join-Path $d 'wallet.dat'))
        $data += [pscustomobject]@{ Path = $d; Pruned = $pruned; Wallets = $wallets; Conf = $conf }
    }
    return [pscustomobject]@{ Daemon = $daemon; Qt = $qt; Version = $ver; DataDirs = $data; Unsafe = $unsafe }
}

# The data folder this node uses: the one adopted at install (state), else $DigiByteDir\Data.
# Called before any mode runs, so every function's $DgbData agrees.
function Initialize-DigiByteDataDir {
    try {
        $s = Read-State
        if ($s.dgbData -and (Test-Path (Join-Path $s.dgbData 'blocks'))) { $script:DgbData = $s.dgbData }
    } catch {}
}

# Stop a DigiByte that this script can't stop over RPC (DigiByte-Qt without server=1).
# Never force-killed: asks the person at the keyboard to close it, and gives up
# cleanly if nobody does, rather than risk the wallet.
function Wait-ForDigiByteClosed([string]$why) {
    if (-not ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt'))) { return }
    $cfg = Read-Conf $DgbConf
    if ($cfg['rpcuser'] -and $cfg['rpcpassword']) {
        try { Invoke-DgbRpc 'stop' | Out-Null } catch {}
    }
    for ($i = 0; $i -lt 20 -and ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')); $i++) { Start-Sleep -Seconds 3 }
    if (-not ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt'))) { return }
    Write-Host ''
    Write-Host "  DigiByte Core is running. $why" -ForegroundColor Yellow
    Write-Host '  Please close it now: File > Exit in the DigiByte window (wait for it to finish).' -ForegroundColor Yellow
    Write-Host '  Waiting up to 10 minutes...' -ForegroundColor Gray
    for ($i = 0; $i -lt 200 -and ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')); $i++) { Start-Sleep -Seconds 3 }
    if ((Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')) {
        throw 'DigiByte Core is still running. Close it (File > Exit) and run the installer again - nothing has been changed yet.'
    }
}

# Use an existing chain + wallet folder: carry its RPC login over, and point its
# digibyte.conf at ours with includeconf, commenting out (not deleting) the settings
# ours now owns. The original conf is kept as digibyte.conf.before-digiasset.
function Use-DigiByteDataDir($cand) {
    Wait-ForDigiByteClosed 'Setup needs to change its settings so the DigiAsset node can use it.'
    $script:DgbData = $cand.Path
    $state = Read-State; $state.dgbData = $cand.Path; Write-State $state

    Ensure-Dir $DigiByteDir
    $ours = Read-Conf $DgbConf
    if (-not ($ours['rpcuser'] -and $ours['rpcpassword']) -and $cand.Conf['rpcuser'] -and $cand.Conf['rpcpassword']) {
        $seed = @("rpcuser=$($cand.Conf['rpcuser'])", "rpcpassword=$($cand.Conf['rpcpassword'])")
        # Keep its RPC port unless the node needs that port itself (14024 is the
        # node's own RPC, a common pick for DigiByte's too): then DigiByte moves to
        # the default, and anything else that used the old port must follow it.
        $reserved = @(5001, 4001, 8080, 8090, 14024, 14025)
        $theirs = 0; try { $theirs = [int]$cand.Conf['rpcport'] } catch {}
        if ($theirs -and ($reserved -notcontains $theirs)) { $seed += "rpcport=$theirs" }
        elseif ($theirs) { Log "  DigiByte's RPC port $theirs is one the DigiAsset node uses, so DigiByte moves to $RpcPort. Update anything else that talked to DigiByte on $theirs." 'WARN' }
        Set-Content -Path $DgbConf -Value $seed -Encoding ASCII
        Log "  kept the RPC login from $($cand.Path)\digibyte.conf" 'OK'
    }

    $userConf = Join-Path $cand.Path 'digibyte.conf'
    if (Test-Path $userConf) {
        $raw = Get-Content $userConf
        if (-not ($raw -match '^\s*includeconf\s*=')) {
            Copy-Item $userConf "$userConf.before-digiasset" -Force
            # Settings ours sets: left active here they would override it (DigiByte takes the first value).
            $owned = 'prune','txindex','server','rpcport','rpcuser','rpcpassword','rpcbind','rpcallowip','listen','disablewallet','dbcache','maxconnections','maxuploadtarget'
            $out = New-Object System.Collections.Generic.List[string]
            $out.Add('# DigiAsset for Windows: the node settings live in ' + $DgbConf + ' (included below).')
            $out.Add('# Your original file is saved next to this one as digibyte.conf.before-digiasset.')
            $out.Add("includeconf=$DgbConf")
            $section = $false
            foreach ($l in $raw) {
                if ($l -match '^\s*\[') { $section = $true }
                if (-not $section -and $l -match '^\s*([A-Za-z0-9_]+)\s*=') {
                    if ($owned -contains $Matches[1].ToLower()) { $out.Add("# (now set in $DgbConf) $l"); continue }
                }
                $out.Add($l)
            }
            Set-Content -Path $userConf -Value $out -Encoding ASCII
            Log "  $userConf now includes $DgbConf (original kept as digibyte.conf.before-digiasset)" 'OK'
        }
    }
    if (($cand.Conf['txindex'] + '') -ne '1') {
        Log '  note: DigiByte will build its transaction index on the next start (a few hours, once). The chain is NOT downloaded again.' 'WARN'
    }
}

# Install-time adoption, before step 1. Returns what was found (for the log).
function Use-ExistingDigiByte {
    $ex = Find-ExistingDigiByte
    $state = Read-State
    if ($ex.Daemon -and -not $state.digibyte -and -not (Test-Path $DgbExeDefault)) {
        if ($ex.Unsafe) {
            Log "  found DigiByte Core $($ex.Version) at $(Split-Path $ex.Daemon), but NOT using it: $($ex.Unsafe), and the maintenance task runs DigiByte as SYSTEM. $DigiByteVersion goes to $DigiByteDir instead; the other copy is not touched." 'WARN'
            Wait-ForDigiByteClosed 'Setup installs its own copy, and two copies must not run at once.'
        } elseif ($ex.Version -and -not (Test-Newer $DigiByteVersion $ex.Version)) {
            Log "  found DigiByte Core $($ex.Version) at $(Split-Path $ex.Daemon) - using it instead of installing a second copy." 'OK'
            Ensure-Dir (Split-Path $DgbExeMarker)
            Set-Content -Path $DgbExeMarker -Value $ex.Daemon -Encoding ASCII
            $state.digibyte = $ex.Version; Write-State $state
        } else {
            $v = if ($ex.Version) { $ex.Version } else { 'an unknown version' }
            Log "  found DigiByte Core $v at $(Split-Path $ex.Daemon) - older than $DigiByteVersion, so $DigiByteVersion goes to $DigiByteDir and is used instead. The old copy is not touched." 'WARN'
            Wait-ForDigiByteClosed 'It is older than this node needs, and two copies must not run at once.'
        }
    }
    foreach ($p in @($ex.DataDirs | Where-Object { $_.Pruned })) {
        Log "  found a PRUNED DigiByte chain at $($p.Path) - a DigiAsset node needs the full chain, so it is not used. Its wallet stays where it is." 'WARN'
    }
    if (-not (Test-Path (Join-Path $DgbData 'blocks')) -and -not $state.dgbData) {
        $cand = @($ex.DataDirs | Where-Object { -not $_.Pruned }) | Select-Object -First 1
        if ($cand) {
            $w = if ($cand.Wallets) { ' and wallet' } else { '' }
            Log "  found an existing DigiByte blockchain$w at $($cand.Path) - using it in place (no re-download)." 'OK'
            Use-DigiByteDataDir $cand
        }
    }
    return $ex
}

# The DigiByte RPC port: what digibyte.conf says, else the default.
function Get-DgbRpcPort {
    $cfg = Read-Conf $DgbConf
    if ($cfg['rpcport']) { try { return [int]$cfg['rpcport'] } catch {} }
    return $RpcPort
}

# A kubo that is NOT IPFS Desktop's: ipfs.exe run by hand or as a Windows service.
function Find-ExternalKubo {
    $procs = @(Get-Process ipfs -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -and ($_.Path -notmatch '\\IPFS Desktop\\') } catch { $false } })
    $svc = @(Get-Service -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'ipfs|kubo' -or $_.DisplayName -match 'ipfs|kubo' })
    $apiUp = Test-IpfsUp
    $desktop = Test-IpfsDesktopInstalled
    $ext = ($procs.Count -gt 0) -or ($svc.Count -gt 0) -or ($apiUp -and -not $desktop)
    $ver = ''
    if ($apiUp) { try { $ver = (Invoke-RestMethod -Uri ((Get-IpfsApi) + 'version') -Method Post -TimeoutSec 10).Version } catch {} }
    $path = ''; if ($procs.Count -gt 0) { try { $path = $procs[0].Path } catch {} }
    return [pscustomobject]@{ External = $ext; Path = $path; Service = ($svc | Select-Object -First 1); ApiUp = $apiUp; Version = $ver; Desktop = $desktop }
}
function Test-ExternalKuboMode { try { return ((Read-State).ipfsMode -eq 'external') } catch { return $false } }

# Write access for Everyone / Users / Authenticated Users / Interactive?
function Test-DirOpenToEveryone([string]$dir) {
    if (-not (Test-Path $dir)) { return $false }
    $open = @('S-1-1-0', 'S-1-5-11', 'S-1-5-32-545', 'S-1-5-4')
    $writeBits = [Security.AccessControl.FileSystemRights]'CreateFiles, AppendData, WriteExtendedAttributes, WriteAttributes, Delete, DeleteSubdirectoriesAndFiles, ChangePermissions, TakeOwnership'
    foreach ($rule in (Get-Acl -LiteralPath $dir).Access) {
        if ($rule.AccessControlType -ne 'Allow') { continue }
        try { $sid = $rule.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value } catch { continue }
        if ($open -contains $sid -and ($rule.FileSystemRights -band $writeBits)) { return $true }
    }
    return $false
}

# ---------------------------------------------------------------------------
#  CHECK MODE  (read-only: what is installed, what is running, what disagrees)
# ---------------------------------------------------------------------------
# Changes nothing and writes no log - safe on any PC, before or after an install,
# and with or without admin rights. Each line is OK, NOTE or PROBLEM.
function Invoke-Check {
    function Say-Line([string]$level, [string]$text) {
        $c = @{ OK = 'Green'; NOTE = 'Yellow'; PROBLEM = 'Red'; INFO = 'Gray' }[$level]
        Write-Host ("  {0,-8} {1}" -f $level, $text) -ForegroundColor $c
        if ($level -eq 'PROBLEM') { $script:CheckProblems++ }
    }
    $script:CheckProblems = 0
    Write-Host "`nDigiAsset for Windows - check (script v$SCRIPT_VERSION, read-only)`n" -ForegroundColor Cyan

    # --- DigiByte ---
    Write-Host 'DigiByte Core' -ForegroundColor White
    $state = Read-State
    $dgbd = Get-Digibyted
    if (Test-Path $dgbd) { Say-Line OK "digibyted: $dgbd ($(Get-FileVersionString $dgbd))" } else { Say-Line INFO "not installed by this script ($dgbd)" }
    $ex = Find-ExistingDigiByte
    if ($ex.Daemon -and ($ex.Daemon -ne $dgbd)) {
        if ($ex.Unsafe) { Say-Line NOTE "another DigiByte install: $(Split-Path $ex.Daemon) ($($ex.Version)) - setup will NOT use it: $($ex.Unsafe)" }
        else { Say-Line NOTE "another DigiByte install: $(Split-Path $ex.Daemon) ($($ex.Version)) - setup uses it if it is $DigiByteVersion or newer" }
    }
    if ((Test-Path $dgbd) -and -not (Test-ExeAdminOnly $dgbd)) { Say-Line PROBLEM "$dgbd (or its folder) can be changed by accounts other than administrators - the maintenance task will not start it as SYSTEM. Run -Mode Repair (as admin)." }
    foreach ($p in $ex.DataDirs) {
        $what = if ($p.Pruned) { 'PRUNED chain - not usable by a DigiAsset node' } else { 'full chain - setup would use it in place' }
        $w = if ($p.Wallets) { ', has a wallet' } else { '' }
        Say-Line NOTE "existing DigiByte data at $($p.Path): $what$w"
    }
    if (Test-Path (Join-Path $DgbData 'blocks')) { Say-Line OK "data folder in use: $DgbData" } else { Say-Line INFO "no blockchain yet at $DgbData" }
    $conf = Read-Conf $DgbConf
    if (-not (Test-Path $DgbConf)) { Say-Line INFO "no $DgbConf yet" }
    elseif (-not ($conf['rpcuser'] -and $conf['rpcpassword'])) { Say-Line PROBLEM "$DgbConf has no rpcuser/rpcpassword - the node can't talk to DigiByte" }
    else {
        Say-Line OK "$DgbConf has an RPC login (port $(Get-DgbRpcPort))"
        if ($conf['prune'] -and $conf['prune'] -ne '0') { Say-Line PROBLEM "prune=$($conf['prune']) - a DigiAsset node needs the full chain (prune=0)" }
        if ($conf['txindex'] -ne '1') { Say-Line PROBLEM 'txindex is not 1 - the node needs the transaction index' }
    }
    $running = (Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')
    if ($running) {
        try {
            $bc = Invoke-DgbRpc 'getblockchaininfo'
            $pct = [math]::Round([double]$bc.verificationprogress * 100, 2)
            Say-Line OK "running, block $($bc.blocks) of $($bc.headers) headers ($pct%)"
        } catch { Say-Line PROBLEM "running, but RPC on port $(Get-DgbRpcPort) did not answer with the login in $DgbConf ($($_.Exception.Message))" }
    } else { Say-Line NOTE 'not running' }

    # --- IPFS ---
    Write-Host "`nIPFS" -ForegroundColor White
    $k = Find-ExternalKubo
    $dv = Get-IpfsDesktopInstalledVersion
    if ($k.Desktop) { Say-Line OK "IPFS Desktop installed$(if ($dv) { " ($dv)" })" }
    if ($k.External) {
        $how = if ($k.Service) { "Windows service '$($k.Service.Name)'" } elseif ($k.Path) { $k.Path } else { 'answering on the API port' }
        Say-Line NOTE "a standalone kubo is present ($how) - setup uses it and does not install IPFS Desktop beside it"
        if ($k.Desktop) { Say-Line PROBLEM 'IPFS Desktop AND a standalone kubo: they compete for ports 4001/5001 - keep one' }
    }
    if ($k.ApiUp) {
        Say-Line OK "API answering at $(Get-IpfsApi) (kubo $($k.Version))"
        if ($k.Version -and (Test-Newer '0.25.0' $k.Version)) {
            Say-Line PROBLEM "kubo $($k.Version) can't sign the pool's identity check (needs 0.25 or newer) - update IPFS"
        }
        try {
            $peers = @((Invoke-RestMethod -Uri ((Get-IpfsApi) + 'swarm/peers') -Method Post -TimeoutSec 15).Peers).Count
            if ($peers -ge 8) { Say-Line OK "$peers peers connected" } else { Say-Line NOTE "only $peers peers connected - is port $((Get-NodePorts).ipfs) forwarded on the router?" }
        } catch {}
    } else { Say-Line PROBLEM "IPFS API not answering at $(Get-IpfsApi) ($script:IpfsApiError)" }

    # --- DigiAsset node ---
    Write-Host "`nDigiAsset node" -ForegroundColor White
    if (Test-Path $NodeExe) { Say-Line OK "$NodeExe ($((Get-Item $NodeExe).LastWriteTime.ToString('yyyy-MM-dd')))" } else { Say-Line INFO "not installed ($NodeExe)" }
    if (Test-Path $NodeConfig) {
        $nc = Read-Conf $NodeConfig
        if ($conf['rpcuser'] -and ($nc['rpcuser'] -ne $conf['rpcuser'] -or $nc['rpcpassword'] -ne $conf['rpcpassword'])) {
            Say-Line PROBLEM 'config.cfg rpcuser/rpcpassword differ from digibyte.conf - run -Mode Repair'
        }
        if ($nc['rpcport'] -and ([int]$nc['rpcport'] -ne (Get-DgbRpcPort))) {
            Say-Line PROBLEM "config.cfg rpcport=$($nc['rpcport']) but DigiByte listens on $(Get-DgbRpcPort) - run -Mode Repair"
        }
        foreach ($i in 0..2) {
            $sec = $nc["psp${i}secret"]
            if ($sec) {
                if ($sec.Length -ge 32) { Say-Line OK "pool $i secret is strong" }
                else { Say-Line NOTE "pool $i secret is the old short kind - the node replaces it when the pool confirms its IPFS identity" }
            }
        }
        $pay = $nc['psp2payout']; if (-not $pay) { $pay = $nc['psp1payout'] }
        if ($pay) { Say-Line OK "payout address: $pay" } else { Say-Line NOTE 'no payout address in config.cfg' }
    } elseif (Test-Path $NodeExe) { Say-Line PROBLEM "$NodeConfig is missing" }
    if (Test-ProcRunning 'DigiAssetWindows') { Say-Line OK 'node running' } elseif (Test-Path $NodeExe) { Say-Line NOTE 'node not running' }

    # --- Security ---
    Write-Host "`nSecurity" -ForegroundColor White
    foreach ($d in @($DigiAssetDir, $DigiByteDir)) {
        if (Test-DirOpenToEveryone $d) { Say-Line PROBLEM "$d can be changed by any account on this PC - run -Mode Repair (as admin) to lock it" }
        elseif (Test-Path $d) { Say-Line OK "$d is closed to other accounts" }
    }
    if (Test-Path $InstalledScript) {
        $raw = Get-Content -Raw $InstalledScript
        if ($raw -match '\$ReleasePublicKey') { Say-Line OK 'auto-updates only install signed releases' }
        else { Say-Line NOTE 'the installed maintenance script predates signed updates - it updates itself on its next run' }
    }
    if (Test-Path $DigiAssetDir) {
        if ((Test-Path $SysScript) -and (Test-PathAdminOnly $SysDir) -and (Test-PathAdminOnly $SysScript)) { Say-Line OK "maintenance script copy is admin-only ($SysScript)" }
        else { Say-Line NOTE "no admin-only maintenance script copy yet ($SysScript) - the next maintenance run (or -Mode Repair) creates it" }
        foreach ($n in @($TaskMaint, $TaskNode)) {
            $t = Get-ScheduledTask -TaskName $n -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($t -and "$(@($t.Actions)[0].Arguments)" -match '-File\s+"([^"]+)"') {
                if ($Matches[1] -eq $SysScript) { Say-Line OK "task $n runs the admin-only copy" }
                else { Say-Line NOTE "task $n runs $($Matches[1]) - moved to the admin-only copy on the next maintenance run" }
            }
        }
        foreach ($f in @($NodeExe, (Join-Path $DigiAssetDir 'DigiAssetWindows-cli.exe'), $InstalledScript)) {
            if ((Test-Path $f) -and -not (Test-PathAdminOnly $f)) { Say-Line NOTE "$f can be changed by non-admin accounts - locked on the next maintenance run" }
        }
        foreach ($d in @((Split-Path -Parent $StateFile), $SysTmp)) {
            if ((Test-Path $d) -and -not (Test-PathAdminOnly $d)) { Say-Line PROBLEM "$d can be changed by non-admin accounts - run -Mode Repair (as admin)" }
        }
    }
    if ((Test-Path $DigiByteDir) -and -not (Test-PathAdminOnly $DigiByteDir)) { Say-Line NOTE "$DigiByteDir (DigiByte program files) is writable by non-admin accounts - locked on the next maintenance run" }

    # --- Ports ---
    Write-Host "`nPorts listening on this PC" -ForegroundColor White
    # port -> what it is for, the programs that should hold it, and whether it must stay local
    $ipfsProcs = @('ipfs', 'IPFS Desktop'); $dgbProcs = @('digibyted', 'digibyte-qt'); $nodeProcs = @('DigiAssetWindows')
    $ports = @(
        @{ Port = 5001;                      What = 'IPFS API';         Owners = $ipfsProcs; Local = $true },
        @{ Port = (Get-NodePorts).ipfs;      What = 'IPFS swarm';       Owners = $ipfsProcs; Local = $false },
        @{ Port = (Get-DgbRpcPort);          What = 'DigiByte RPC';     Owners = $dgbProcs;  Local = $true },
        @{ Port = (Get-NodePorts).dgb;       What = 'DigiByte P2P';     Owners = $dgbProcs;  Local = $false },
        @{ Port = 8090;                      What = 'node web console'; Owners = $nodeProcs; Local = $true },
        @{ Port = 14024;                     What = 'node RPC';         Owners = $nodeProcs; Local = $true }
    )
    foreach ($e in $ports) {
        $p = $e.Port
        $l = @(Get-NetTCPConnection -State Listen -LocalPort $p -ErrorAction SilentlyContinue)
        if ($l.Count -eq 0) { Say-Line INFO ("{0,-6} {1}: nothing listening" -f $p, $e.What); continue }
        $names = @($l | ForEach-Object { try { (Get-Process -Id $_.OwningProcess -ErrorAction Stop).ProcessName } catch { "pid $($_.OwningProcess)" } } | Select-Object -Unique)
        $public = @($l | Where-Object { $_.LocalAddress -notin @('127.0.0.1', '::1') }).Count -gt 0
        $where = if ($public) { 'all interfaces' } else { 'local only' }
        $line = "{0,-6} {1}: {2} ({3})" -f $p, $e.What, ($names -join ', '), $where
        $foreign = @($names | Where-Object { $e.Owners -notcontains $_ })
        if ($foreign.Count -gt 0) { Say-Line PROBLEM "$line - another program holds this port; $($e.What) can't use it" }
        elseif ($public -and $e.Local) { Say-Line PROBLEM "$line - should be local only" }
        else { Say-Line OK $line }
    }

    Write-Host ''
    if ($script:CheckProblems -eq 0) { Write-Host 'No problems found.' -ForegroundColor Green }
    else { Write-Host "$script:CheckProblems problem(s) found. Most are fixed by:  -Mode Repair  (as administrator)" -ForegroundColor Yellow }
}

# ---------------------------------------------------------------------------
#  INSTALL MODE
# ---------------------------------------------------------------------------
function Invoke-Install {
    # Safety net: the entry point already guarantees elevation before we get
    # here (it relaunches under UAC). This just refuses to run privileged steps
    # if the function is somehow called without admin.
    if (-not (Test-Admin)) { throw 'Administrator rights are required to install.' }

    Ensure-Dir $DigiAssetDir; Ensure-Dir $DigiByteDir; Ensure-Dir $LogDir
    Log "===== DigiAsset for Windows - installer (script v$SCRIPT_VERSION) =====" 'OK'
    Protect-InstallDirs   # also creates the admin-only download folder

    $localIp = Get-LocalIPv4

    Write-Host ""
    Write-Host "This sets your PC up to HOST DigiAsset content and EARN DGB from the DigiStamp" -ForegroundColor White
    Write-Host "pool. It installs and auto-starts everything, and keeps it updated for you:" -ForegroundColor White
    Write-Host ""
    Write-Host "  * DigiByte Core wallet   (GUI window) -> $DigiByteDir" -ForegroundColor Gray
    Write-Host "  * IPFS Desktop           (tray icon)  -> installed for your user" -ForegroundColor Gray
    Write-Host "  * DigiAsset for Windows  (dashboard)  -> $DigiAssetDir" -ForegroundColor Gray
    Write-Host "  These open as real apps (taskbar + tray) and start when you log in." -ForegroundColor Gray
    Write-Host ""
    Write-Host "BEFORE YOU BEGIN - set up your home router so the internet can reach this node." -ForegroundColor Yellow
    Write-Host "Your PC's Windows firewall is opened automatically, but your ROUTER is NOT -" -ForegroundColor Yellow
    Write-Host "you must add a Port Forward / NAT rule for each port below." -ForegroundColor Yellow
    Write-Host ""
    if ($localIp) {
        Write-Host "  This PC's local IP is  " -ForegroundColor Gray -NoNewline
        Write-Host $localIp -ForegroundColor Green -NoNewline
        Write-Host "   <-- forward the ports below TO this address" -ForegroundColor Gray
    } else {
        Write-Host "  Find this PC's local IP by running:  ipconfig   (use the 'IPv4 Address')" -ForegroundColor Gray
    }
    Write-Host ""
    Write-Host "  On your router, forward these to that local IP:" -ForegroundColor Gray
    Write-Host ""
    $pre = Get-NodePorts
    if ($IpfsPort) { $pre.ipfs = $IpfsPort }; if ($DigiBytePort) { $pre.dgb = $DigiBytePort }
    Write-Host "     PORT    PROTOCOL   WHAT IT HOSTS" -ForegroundColor Cyan
    Write-Host ("     {0,-7} TCP        DigiAsset / IPFS   " -f $pre.ipfs) -ForegroundColor White -NoNewline
    Write-Host "(REQUIRED - how the pool verifies + pays you)" -ForegroundColor Yellow
    Write-Host ("     {0,-7} UDP        DigiAsset / IPFS   (recommended - QUIC, faster peers)" -f $pre.ipfs) -ForegroundColor White
    Write-Host ("     {0,-7} TCP        DigiByte peers     (recommended - helps host DigiByte)" -f $pre.dgb) -ForegroundColor White
    Write-Host ""
    Write-Host "  Do NOT forward 5001, 14022, or 8090 - those must stay PRIVATE (local only)." -ForegroundColor Red
    Write-Host ""
    Write-Host "Windows will show a few security popups during install - please APPROVE them all:" -ForegroundColor Yellow
    Write-Host "  * 'Do you want to allow this app to make changes to your device?' (UAC)  -> YES" -ForegroundColor Yellow
    Write-Host "  * 'Allow this app through the firewall?' (DigiByte / IPFS / node)  -> ALLOW (both networks)" -ForegroundColor Yellow
    Write-Host "  They're expected and safe - the install can't finish without them." -ForegroundColor Yellow
    Write-Host ""
    Write-Host "Heads up: DigiByte's first sync can take many HOURS - sometimes a DAY or two." -ForegroundColor Yellow
    Write-Host "It's a big blockchain :)  Just leave the PC on and logged in while it catches up." -ForegroundColor Yellow
    Write-Host ""
    Write-Host "Nothing here spends your coins." -ForegroundColor Green -NoNewline
    Write-Host "  (These router steps are shown again at the end.)" -ForegroundColor DarkGray
    Write-Host ""
    # From here the install runs start to finish with NO questions. Everything that
    # used to be a prompt is either derived automatically (payout address, full vs
    # lean) or has a default that is right for essentially everyone (pool URL).
    # Advanced users override with -PayoutAddress / -PoolServer / -Lean.

    # 0. Payout address ------------------------------------------------------
    # NOT resolved here: the address is created in the user's own DigiByte wallet,
    # which does not exist until step 1 installs and starts DigiByte Core. See
    # Resolve-PayoutAddress, called in step 3 just before config.cfg is written.
    $treasury = Get-TreasuryInfo   # pool's published treasury address + balance (may be $null if unreachable)
    Write-Host "`n--- Your hosting earnings ---" -ForegroundColor Cyan
    Write-Host 'Earnings are paid into the DigiByte wallet this installer sets up on THIS PC.' -ForegroundColor White
    Write-Host 'You do not need an address, an exchange account, or an existing wallet.' -ForegroundColor White
    Write-Host ''
    Write-Host 'Please be realistic about earnings:' -ForegroundColor Yellow
    Write-Host '  * Payments are TINY - this is a tip jar for hosting, not a salary.' -ForegroundColor White
    Write-Host '  * You are ONLY paid when the pool TREASURY has funds. The treasury is' -ForegroundColor White
    Write-Host '    shared out among all verified nodes; when it is empty, nobody is paid' -ForegroundColor White
    Write-Host '    that period. The pool never pays money it does not have.' -ForegroundColor White
    Write-Host "  * See the live treasury balance + every payout at $PoolServer" -ForegroundColor White
    if ($treasury -and $treasury.donationAddress) {
        Write-Host "  * Pool treasury (donation) address: $($treasury.donationAddress)" -ForegroundColor Gray
    }
    Write-Host ''

    # Ask everything now, before a single byte is downloaded, so the rest of the
    # install is genuinely walk-away.
    Get-InstallAnswers

    # 0b. Which pool to join --------------------------------------------------
    # No prompt: the default is correct for everyone except someone running their
    # own pool, and that person passes -PoolServer. Asking a non-technical user to
    # judge a URL gains nothing and is one more thing to get wrong.
    if ($PoolServer -match '127\.0\.0\.1|localhost') {
        Log '  pool URL is a localhost address - only correct ON the pool server itself.' 'WARN'
    }
    Log "  this node will join: $PoolServer"

    # --- Prerequisites ------------------------------------------------------
    # Internet: everything below downloads from GitHub / IPFS. Fail fast + clearly
    # instead of a cryptic "could not download" halfway through.
    Log 'Checking internet connection...' 'STEP'
    try { Invoke-WebRequest 'https://github.com' -UseBasicParsing -Method Head -TimeoutSec 15 | Out-Null; Log '  internet OK.' 'OK' }
    catch { throw "Can't reach the internet (couldn't contact github.com). Connect to the internet and re-run this installer - re-running is safe and resumes where it left off." }

    # Disk space: a full archival node + fast-sync snapshot is tens of GB. Warn
    # BEFORE downloading so a small disk doesn't fill up mid-sync with weird errors.
    # Also decides FULL vs LEAN, which used to be a prompt. Free space is exactly what
    # that choice depends on, so measuring it answers the question better than asking
    # a user who has no way to judge. -Lean still forces lean explicitly.
    # Measure first, decide after - so a failure to READ the disk is shrugged off
    # while a genuine "not enough space" still stops the install.
    $freeGB = $null; $driveName = ''
    try {
        $drive = New-Object System.IO.DriveInfo((Split-Path $DigiByteDir -Qualifier) + '\')
        $freeGB = [math]::Round($drive.AvailableFreeSpace / 1GB, 1)
        $driveName = $drive.Name
    } catch { Log '  (could not check free disk space - continuing)' 'WARN' }

    # A re-run on a working node: the chain already sits on this disk, so its own size
    # must not block a repair. Warn instead of refusing.
    $haveChain = Test-Path (Join-Path $DgbData 'blocks')
    if (($null -ne $freeGB) -and $haveChain -and ($freeGB -lt 25)) {
        Log "  disk space: only $freeGB GB free on $driveName (the existing blockchain uses the rest) - continuing the repair, but free some space soon." 'WARN'
    } elseif ($null -ne $freeGB) {
        if ($freeGB -lt 25) {
            throw "Not enough disk space: $freeGB GB free on drive $driveName, and this needs at least 25 GB to install and sync. Free up space (or point -DigiByteDir at a bigger drive) and re-run."
        }
        if ($freeGB -lt 70) {
            $script:LeanNode = $true
            Log "  disk space: $freeGB GB free on $driveName - installing a LEAN node automatically." 'WARN'
            Log '  lean skips the optional service indexes to fit. It still hosts DigiAssets and is still paid.'
        } else {
            Log "  disk space: $freeGB GB free on $driveName - OK." 'OK'
        }
    }

    if ($script:LeanNode) { Log '  node type: LEAN (optional service indexes skipped).' }
    else { Log '  node type: FULL public service node - also serves DigiByte light clients + explorers.' 'OK' }

    Log 'Checking prerequisites (Visual C++ x64 runtime the node needs)...' 'STEP'
    Ensure-VCRuntime

    # 0c. DigiByte / IPFS already on this PC? Use them rather than install beside them.
    Log 'Looking for DigiByte Core and IPFS already on this PC...' 'STEP'
    $null = Use-ExistingDigiByte

    # 1. DigiByte (GUI wallet) -----------------------------------------------
    # A re-run on a live box: never downgrade DigiByte (the maintenance task may have
    # moved it past the pin) and never install over a running wallet - NSIS fails on
    # its locked files. Keep an equal-or-newer install; otherwise back up the wallets,
    # stop DigiByte cleanly and hold the supervisor pause, as the 9.26.6 notes ask.
    $haveDgb = ''
    try { $haveDgb = (Read-State).digibyte } catch {}
    if ((Test-Path (Get-Digibyted)) -and $haveDgb -and -not (Test-Newer $DigiByteVersion $haveDgb)) {
        Step 1 "DigiByte Core $haveDgb is already installed (pin $DigiByteVersion) - keeping it."
        $script:InstalledDigiByte = $haveDgb
    } else {
        Step 1 "Installing DigiByte Core $DigiByteVersion (wallet GUI)..."
        $dgbWasRunning = (Test-ProcRunning 'digibyted') -or (Test-ProcRunning 'digibyte-qt')
        if ($dgbWasRunning) {
            Set-SupervisorPause "installer: updating DigiByte to $DigiByteVersion"
            Backup-DigiByteWallets "before-v$DigiByteVersion" | Out-Null
            Stop-DigiByteGracefully
        }
        try { Install-DigiByteBinaries (Resolve-DigiByteAsset "v$DigiByteVersion") }
        finally { if ($dgbWasRunning) { Clear-SupervisorPause } }
        $script:InstalledDigiByte = $DigiByteVersion
    }
    $rpc = Write-DigiByteConf
    Protect-SecretFile $DgbConf   # digibyte.conf holds the RPC password (B-INST7)
    Restore-Snapshot   # fast-sync: extract pre-synced blockchain + chain.db before first launch (fresh install only)
    Repair-DigiByteLaunch   # data-folder conf, Qt's data folder, shortcuts - before the first launch
    if (Get-ScheduledTask -TaskName $TaskDigiByte -ErrorAction SilentlyContinue) { Unregister-ScheduledTask -TaskName $TaskDigiByte -Confirm:$false }  # drop legacy headless task
    if (-not $NoStartOnLogon) { Register-GuardedLogonTask $TaskWallet (Get-DigiByteQt) $DigiByteDir 'digibyte-qt' (Get-DgbQtArgs) }
    Start-DigiByteWallet | Out-Null
    Log '  DigiByte wallet (GUI) running + opens at every logon. Blockchain syncs in the background.' 'OK'
    Log '  what this does: runs a FULL DigiByte node - validates + relays the blockchain for the whole network, not just your wallet.'

    # 2. IPFS Desktop (GUI) --------------------------------------------------
    Step 2 'Installing IPFS Desktop (GUI, tray icon)...'
    if (Get-ScheduledTask -TaskName $TaskIpfs -ErrorAction SilentlyContinue) { Unregister-ScheduledTask -TaskName $TaskIpfs -Confirm:$false }  # drop legacy headless kubo task
    # An install that predates IPFS Desktop set a MACHINE-level IPFS_PATH pointing
    # at our old ipfs-repo. kubo honours that env var, and IPFS Desktop runs kubo -
    # so leaving it set silently points Desktop at the stale repo instead of its
    # own. Clear it, but ONLY when it still points at our legacy folder, so an
    # operator who deliberately set IPFS_PATH elsewhere is left alone.
    try {
        $staleIpfsPath = [Environment]::GetEnvironmentVariable('IPFS_PATH', 'Machine')
        if ($staleIpfsPath -and ($staleIpfsPath.TrimEnd('\') -ieq $LegacyIpfsRepo.TrimEnd('\'))) {
            [Environment]::SetEnvironmentVariable('IPFS_PATH', $null, 'Machine')
            $env:IPFS_PATH = $null
            Log '  cleared a stale machine-level IPFS_PATH left by the old headless kubo install.' 'OK'
        }
    } catch { Log "  (could not check IPFS_PATH: $($_.Exception.Message))" 'WARN' }
    $kubo = Find-ExternalKubo
    if ($kubo.External -and -not $kubo.Desktop) {
        $state = Read-State; $state.ipfsMode = 'external'; Write-State $state
        $ipfsVer = "kubo $($kubo.Version)"
        $how = if ($kubo.Service) { "the Windows service '$($kubo.Service.Name)'" } elseif ($kubo.Path) { $kubo.Path } else { "the IPFS answering at $(Get-IpfsApi)" }
        Log "  using the IPFS already on this PC ($how, kubo $($kubo.Version)) - IPFS Desktop is not installed beside it." 'OK'
        if ($kubo.Path) { Add-ProgramAllowRule 'IPFS (kubo)' $kubo.Path }
        if (-not $kubo.ApiUp) { throw "the IPFS on this PC is not answering at $(Get-IpfsApi) - start it (or set its API to that address) and run the installer again." }
        if ($kubo.Version -and (Test-Newer '0.25.0' $kubo.Version)) {
            Log "  kubo $($kubo.Version) can't sign the pool's identity check (0.25 or newer can). Update it, or the pool stops paying this node once its grace period ends." 'WARN'
        }
    } else {
        $ipfsVer = Install-IpfsDesktop
        # Pre-authorize BEFORE the first launch. Step 4's Ensure-Firewall runs too late:
        # by then kubo has already bound 4001 and Windows has already shown its prompt.
        Add-IpfsFirewallRules
        Start-IpfsDesktop | Out-Null
        Log '  IPFS Desktop running (tray icon) + auto-starts at logon.' 'OK'
    }
    Log '  what this does: IPFS stores the DigiAsset files; your node PINS them so they stay online for everyone.'

    # 3. DigiAsset node ------------------------------------------------------
    Step 3 'Installing DigiAsset for Windows (latest release)...'
    # A re-run on a live box: pause the login supervisor so it cannot relaunch the
    # old node exe while it is being replaced.
    Set-SupervisorPause 'installer: replacing the node binaries'
    try { Install-DigiAsset } finally { Clear-SupervisorPause }
    # The node depends on IPFS + DigiByte RPC - wait for them before launching so
    # it doesn't FATAL on an IPFS timeout. (The logon task, registered in step 5,
    # does the same wait every login.) Registered/launched after step 5 copies
    # the script the launch task runs.
    #
    # This wait now also has to happen BEFORE config.cfg is written: the payout
    # address is created in the local DigiByte wallet, which needs RPC answering.
    Log '  waiting for IPFS + DigiByte to be ready before the node starts...'
    Wait-ForIpfs 300 | Out-Null
    if ((Set-NetworkFootprint).ipfs) {   # light on the router; IPFS reads it at start
        Set-SupervisorPause 'IPFS settings'
        try { Stop-IpfsDesktop; Start-IpfsDesktop | Out-Null; Wait-ForIpfs 300 | Out-Null } finally { Clear-SupervisorPause }
    }
    Wait-ForDigiByteRpc 300 | Out-Null
    Ensure-DigiByteWallet      # a fresh DigiByte Core has no wallet until one is created
    Resolve-PayoutAddress      # creates the payout address in that wallet (no prompt)
    Write-NodeConfig $rpc
    Sync-NodeRpcConfig
    Protect-SecretFile $NodeConfig   # config.cfg mirrors the RPC password (B-INST7)
    if ($IpfsPort -or $DigiBytePort) { Log '  setting the ports you chose...' 'STEP'; Set-NodePorts $IpfsPort $DigiBytePort; Wait-ForIpfs 300 | Out-Null; Wait-ForDigiByteRpc 300 | Out-Null }
    Protect-Wallet             # applies the passphrase collected up front; may restart the wallet + re-wait for RPC
    Start-Node | Out-Null
    Log '  DigiAsset node dashboard started.' 'OK'
    Set-AppPins   # Start > DigiAsset for Windows, and the taskbar on Windows 11

    # 4. Firewall + automatic router forward ---------------------------------
    Step 4 'Opening the local firewall + trying to auto-forward on your router...'
    Ensure-Firewall
    $ports = Get-NodePorts
    Log "  local firewall now allows inbound $($ports.ipfs)/TCP + $($ports.ipfs)/UDP (DigiAsset/IPFS) and $($ports.dgb)/TCP (DigiByte)." 'OK'
    if (-not $NoUpnp) {
        Log '  attempting automatic router port-forward (UPnP)...' 'STEP'
        $upnpAny = Invoke-UpnpForward
        if ($upnpAny) { Log "  UPnP forward attempted - the port $($ports.ipfs) reachability test below confirms it." 'OK' }
        else { Log "  UPnP could not map the ports - forward $($ports.ipfs) (+ $($ports.dgb)) on your router manually (see summary)." 'WARN' }
    } else {
        Log '  You must forward these on your home router - see the summary below.' 'WARN'
    }
    Log "  why this matters: without an open port $($ports.ipfs), the pool cannot verify you, so you are NOT paid and cannot host for others."

    # 5. Maintenance task ----------------------------------------------------
    Step 5 'Installing the auto-update + self-heal maintenance task...'
    # Stage THIS script at $SysScript (admin-only) - the node launch task and the
    # maintenance task both run it - and the handy copy at $InstalledScript. Copy
    # the running file (the administrator chose to run it: it is the trust anchor);
    # if that isn't possible (e.g. it was launched from memory), download it. Then
    # confirm + log.
    $staged = $false
    $from = $null
    if ($PSCommandPath -and (Test-Path $PSCommandPath)) { $from = (Resolve-Path -LiteralPath $PSCommandPath).Path }
    if (-not $from) {
        try {
            # The signed release copy if there is one; master only as the first-install fallback.
            $dl = Join-Path $Tmp 'setup-staged.ps1'
            if (-not (Get-VerifiedReleaseFile (Get-ReleaseChecksums) 'setup-digiasset.ps1' $dl)) { Get-File $RawScriptUrl $dl 3 | Out-Null }
            if (Test-Path $dl) { $from = $dl }
        } catch {}
    }
    if ($from) {
        try {
            if ($from -ne $SysScript) { Install-LockedFile $from $SysScript }
            if ($from -ne $InstalledScript) { Install-LockedFile $from $InstalledScript }
            $staged = (Test-Path $SysScript)
        } catch { Log "  (could not stage the script: $($_.Exception.Message))" 'WARN' }
    }
    if ($staged) { Log "  installer staged at $SysScript (and $InstalledScript)" 'OK'; Repair-TaskScriptPaths }
    else { Log "  WARNING: could not stage $SysScript (node will start directly instead)." 'WARN' }

    # Drop the companion tools next to the node so they are always handy. They
    # live in node/ in the repo but are staged FLAT into C:\DigiAssetWindows.
    Update-NodeTools
    # Node logon task. If the script is staged, use the dependency-aware launcher
    # (waits for IPFS + DigiByte). If not, fall back to launching the node exe
    # directly so it still starts at logon (never point the task at a missing file).
    if (-not $NoStartOnLogon) {
        if ($staged) {
            Register-NodeLaunchTask
            Log '  node set to wait for its dependencies + start at every logon.' 'OK'
        } else {
            Register-GuardedLogonTask $TaskNode $NodeExe $DigiAssetDir 'DigiAssetWindows'
            Log '  node set to start at every logon (direct launch).' 'WARN'
        }
    }
    # Record what we installed so Service mode knows the baseline. The DigiAsset
    # release is the one Install-DigiAsset actually installed, in both markers
    # (Set-InstalledDigiAssetTag); the state written below carries it too.
    $instTag = if ($script:ReleaseSums) { $script:ReleaseSums.Tag } else { Get-DigiAssetLatestTag }
    if ($instTag) { Set-InstalledDigiAssetTag $instTag }
    $state = Read-State
    $state.digibyte  = $(if ($script:InstalledDigiByte) { $script:InstalledDigiByte } else { $DigiByteVersion })
    $state.kubo      = "$ipfsVer"   # IPFS Desktop version (field name kept for compatibility)
    $state.digiasset = $instTag
    $state.script    = $SCRIPT_VERSION
    # An always-on node must not sleep: asleep, it is as down as after a reboot with
    # no auto-login. Plugged-in (AC) sleep + hibernate only; battery is left alone.
    try {
        powercfg /change standby-timeout-ac 0 | Out-Null
        powercfg /change hibernate-timeout-ac 0 | Out-Null
        Log '  power: set to never sleep while plugged in (always-on node).' 'OK'
    } catch { Log "  (could not change sleep settings: $($_.Exception.Message))" 'WARN' }
    # Who the logon tasks run as, so the SYSTEM maintenance task can recreate them.
    $state.user         = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    $state.startOnLogon = "$(-not $NoStartOnLogon)"
    Write-State $state
    Register-MaintenanceTask
    Log "  maintenance task '$TaskMaint' registered (boot + every 6h)." 'OK'

    Confirm-NodeStack | Out-Null   # everything up before the reachability test and the summary

    # 6. Reachability --------------------------------------------------------
    Step 6 "Testing whether port $($ports.ipfs) is reachable from the internet..."
    Start-Sleep 2
    $reach = Test-IpfsPortOpen
    if ($reach -eq $true) { Log "  SUCCESS: port $($ports.ipfs) is OPEN. You are set to be verified + paid." 'OK' }
    elseif ($reach -eq $false) { Log "  Port $($ports.ipfs) is NOT reachable yet - forward it on your router (below), then re-test." 'WARN' }
    # $null = the online test itself could not run; that says nothing about the router.
    else { Log "  Could not run the online port test right now - re-check later with $DigiAssetDir\monitor-node.ps1." 'WARN' }

    # Save a treasury/earnings note the user can always find.
    $treasuryNote = Join-Path $DigiAssetDir 'TREASURY.txt'
    try {
        $note = @(
            'DigiStamp pool - earnings & treasury',
            '',
            "Your payout address : $(if ($PayoutAddress) { $PayoutAddress } else { '(not set yet - the maintenance run will create one)' })",
            'This address lives in the DigiByte wallet on THIS PC. Open the DigiByte',
            'wallet to see your earnings arrive - there is nothing else to set up.',
            "Pool                : $PoolServer"
        )
        if ($treasury -and $treasury.donationAddress) {
            $note += "Treasury address    : $($treasury.donationAddress)"
            if ($null -ne $treasury.treasuryBalance) { $note += ("Treasury at install : {0} DGB" -f $treasury.treasuryBalance) }
        }
        $note += @(
            '',
            'Payments are TINY and are only shared when the treasury has funds,',
            'split among all verified nodes. When the treasury is empty, nobody is',
            'paid that period - the pool never pays money it does not have.',
            '',
            "See the live treasury balance + every payout any time at:  $PoolServer"
        )
        Set-Content -Path $treasuryNote -Value $note -Encoding UTF8
    } catch {}

    # Is the payout address in THIS PC's wallet? Only then do "earnings arrive in the
    # wallet on this PC" and the wallet-backup advice describe the user's earnings - a
    # pasted exchange or other-wallet address gets paid there instead.
    $payoutLocal = $false
    if ($PayoutAddress) {
        try {
            $wn = ''; try { $w = @(Invoke-DgbRpc 'listwallets'); if ($w.Count -gt 0) { $wn = "$($w[0])" } } catch {}
            $info = if ($wn) { Invoke-DgbWalletRpc $wn 'getaddressinfo' "[`"$PayoutAddress`"]" } else { Invoke-DgbRpc 'getaddressinfo' "[`"$PayoutAddress`"]" }
            $payoutLocal = [bool]$info.ismine
        } catch {}
    }

    # Summary ----------------------------------------------------------------
    Write-Host "`n===== Done =====" -ForegroundColor Green
    Write-Host 'Everything is installed, auto-starting on boot, and self-updating.' -ForegroundColor White
    Write-Host ''
    Write-Host 'ABOUT EARNINGS:' -ForegroundColor Cyan
    if ($PayoutAddress -and -not $payoutLocal) {
        Write-Host '  * Earnings are paid to the address you gave - check that wallet to see them.' -ForegroundColor White
        Write-Host "    Your payout address: $PayoutAddress" -ForegroundColor Gray
    } elseif ($PayoutAddress) {
        Write-Host '  * Earnings go into the DigiByte wallet on THIS PC - open it to see them.' -ForegroundColor White
        Write-Host "    Your payout address: $PayoutAddress" -ForegroundColor Gray
    } else {
        Write-Host '  * No payout address yet (DigiByte was still starting). The maintenance' -ForegroundColor Yellow
        Write-Host '    task creates one automatically within the hour - nothing for you to do.' -ForegroundColor Yellow
    }
    Write-Host '  * Payments are TINY and only shared when the pool treasury has funds.' -ForegroundColor White
    if ($treasury -and $treasury.donationAddress) {
        Write-Host "  * Pool treasury address: $($treasury.donationAddress)" -ForegroundColor Gray
    }
    Write-Host "  * See what is in the treasury any time at $PoolServer" -ForegroundColor White
    Write-Host "  * Saved for you: $treasuryNote" -ForegroundColor Gray
    Write-Host ''
    Write-Host 'YOUR APPS (taskbar + tray):' -ForegroundColor Cyan
    Write-Host '  * DigiByte wallet + DigiAsset dashboard open as windows; IPFS Desktop sits in the tray.' -ForegroundColor White
    if ($NoStartOnLogon) {
        Write-Host '  * You chose NOT to auto-start on logon - launch them yourself when you want them.' -ForegroundColor Yellow
    } else {
        Write-Host '  * They start automatically every time you LOG IN.' -ForegroundColor White
    }
    Write-Host ''
    $al = Get-AutologonStatus ([Security.Principal.WindowsIdentity]::GetCurrent().Name)
    if ($al.Enabled) {
        Write-Host 'AFTER A REBOOT:' -ForegroundColor Cyan
        Write-Host "  * Windows auto-logs in as $($al.User) and everything starts on its own." -ForegroundColor White
    } else {
        Write-Host 'RECOMMENDED - SO THE NODE COMES BACK AFTER A REBOOT:' -ForegroundColor Yellow
        Write-Host "  $($al.Problem)" -ForegroundColor Yellow
        Write-Host '  These are desktop apps, so they run while you are LOGGED IN. Windows Update reboots' -ForegroundColor White
        Write-Host '  on its own; set up auto-login with Microsoft Sysinternals Autologon (free, official):' -ForegroundColor White
        Write-Host '     https://learn.microsoft.com/sysinternals/downloads/autologon' -ForegroundColor Green
        Write-Host '  Run it once, enter your Windows password, click Enable. (Or re-run this installer.)' -ForegroundColor White
    }
    Write-Host ''
    Write-Host 'WHAT HAPPENS NOW:' -ForegroundColor Cyan
    Write-Host '  * DigiByte is syncing the blockchain (hours the first time) - watch it in the wallet.' -ForegroundColor White
    Write-Host '  * The node waits for IPFS + DigiByte to be ready before it starts (a short delay is normal).' -ForegroundColor White
    Write-Host '  * Once synced, the node registers with the pool automatically.' -ForegroundColor White
    Write-Host "  * Update + health checks run on every boot and every 6 hours." -ForegroundColor White
    Write-Host ''
    Write-Host 'YOUR SETTINGS (all in one documented file; edit then restart the node):' -ForegroundColor Cyan
    Write-Host "  * Config file : $NodeConfig" -ForegroundColor Gray
    Write-Host '                  (to edit: open it in Notepad - only you and Administrators can.' -ForegroundColor DarkGray
    Write-Host '                   Every setting has a # comment explaining it. Restart the node after.)' -ForegroundColor DarkGray
    Write-Host "  * Pool joined : $PoolServer   (key: psp2server - DigiStamp Pool)" -ForegroundColor Gray
    Write-Host "  * Payout addr : $(if ($PayoutAddress) { $PayoutAddress } else { '(pending - created automatically)' })   (key: psp2payout; change with -PayoutAddress)" -ForegroundColor Gray
    Write-Host '  * In the node window, the "PSP Pool" line reads "reachable" once it connects to' -ForegroundColor Gray
    Write-Host '    the pool. If it says "unreachable", double-check psp2server is the pool PUBLIC' -ForegroundColor Gray
    Write-Host '    https URL (not 127.0.0.1) and that the pool is online.' -ForegroundColor Gray
    Write-Host ''
    Write-Host 'HANDY COMMANDS (Administrator PowerShell):' -ForegroundColor Cyan
    Write-Host "  * Check status : powershell -ExecutionPolicy Bypass -File $DigiAssetDir\monitor-node.ps1" -ForegroundColor Gray
    Write-Host "  * Stop / remove: powershell -ExecutionPolicy Bypass -File $DigiAssetDir\stop-node.ps1" -ForegroundColor Gray
    Write-Host "  * Logs         : $LogFile" -ForegroundColor Gray

    # Live status so you can see, at a glance, what's actually up right now.
    Write-Host ''
    Write-Host 'STATUS RIGHT NOW:' -ForegroundColor Cyan
    Start-Sleep -Seconds 3
    if (Test-ProcRunning 'digibyte-qt') { Write-Host '  [OK]   DigiByte wallet    - running (a window is open; it will sync for hours/days)' -ForegroundColor Green }
    else { Write-Host '  [WARN] DigiByte wallet    - not detected (look for its window / re-open it)' -ForegroundColor Yellow }
    if (Test-IpfsUp) { Write-Host '  [OK]   IPFS Desktop       - API responding on :5001' -ForegroundColor Green }
    elseif (Test-ProcRunning 'IPFS Desktop') { Write-Host '  [WARN] IPFS Desktop       - running, API still starting (give it a minute)' -ForegroundColor Yellow }
    else { Write-Host '  [FAIL] IPFS Desktop       - not running (check the tray)' -ForegroundColor Red }
    if (Test-ProcRunning 'DigiAssetWindows') { Write-Host '  [OK]   DigiAsset node      - running' -ForegroundColor Green }
    else { Write-Host '  [WARN] DigiAsset node      - not up yet. It waits for IPFS + DigiByte and retries at' -ForegroundColor Yellow
           Write-Host '                              logon. If its window shows an error, re-run monitor-node.ps1.' -ForegroundColor Yellow }
    Write-Host ''
    Write-Host 'Re-check any time:  powershell -ExecutionPolicy Bypass -File ' -ForegroundColor Gray -NoNewline
    Write-Host "$DigiAssetDir\monitor-node.ps1" -ForegroundColor Green

    # Last thing on screen (most visible) - securing the wallet is a MUST.
    Write-Host ''
    Write-Host '============================================================' -ForegroundColor Yellow
    Write-Host ' ONE MORE THING - BACK UP YOUR WALLET (IMPORTANT)' -ForegroundColor Yellow
    Write-Host '============================================================' -ForegroundColor Yellow
    if ($payoutLocal) {
        Write-Host '  Your wallet is already created and your payout address is already in it.' -ForegroundColor White
        Write-Host '  Your earnings live in THIS wallet, on THIS PC - so protect it:' -ForegroundColor White
    } else {
        Write-Host '  This PC has a DigiByte wallet (the node needs one). Your payouts go to the address' -ForegroundColor White
        Write-Host '  you gave, but any DGB you keep on this PC lives in this wallet - so protect it:' -ForegroundColor White
    }
    Write-Host '   1. Open the DigiByte wallet (it is starting now / on your taskbar).' -ForegroundColor White
    Write-Host '   2. File > Backup Wallet... -> save wallet.dat somewhere safe/offline.' -ForegroundColor White
    Write-Host '      Without a backup, a dead disk or a Windows reinstall loses the earnings.' -ForegroundColor Red
    Write-Host '   3. OPTIONAL - Settings > Encrypt Wallet -> set a passphrase and WRITE IT DOWN.' -ForegroundColor White
    Write-Host '      Only do this if you will not lose the passphrase: lose it and the coins are' -ForegroundColor Red
    Write-Host '      GONE, and nobody can recover them. Receiving payouts works either way.' -ForegroundColor Red
    Write-Host '============================================================' -ForegroundColor Yellow

    # VERY LAST on screen (most visible) - the one manual action to get hosting + paid.
    Write-Host ''
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host ' LAST STEP - FORWARD THESE PORTS ON YOUR ROUTER' -ForegroundColor Cyan
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host '  Your Windows firewall is ALREADY open. The installer tried UPnP - if the' -ForegroundColor White
    Write-Host "  port $($ports.ipfs) test earlier did NOT say OPEN, add these on your router MANUALLY:" -ForegroundColor White
    Write-Host ''
    if ($localIp) {
        Write-Host '  Forward them TO this PC:  ' -ForegroundColor Gray -NoNewline
        Write-Host $localIp -ForegroundColor Green
    } else {
        Write-Host '  Find this PC IP with  ipconfig  (the IPv4 Address) and forward TO it.' -ForegroundColor Gray
    }
    Write-Host ("     TCP {0,-6}  DigiAsset / IPFS hosting  (REQUIRED - the pool verifies + pays you)" -f $ports.ipfs) -ForegroundColor White
    Write-Host ("     UDP {0,-6}  DigiAsset / IPFS (QUIC)   (recommended - faster peer connections)" -f $ports.ipfs) -ForegroundColor White
    Write-Host ("     TCP {0,-6}  DigiByte hosting          (recommended - serve DigiByte peers)" -f $ports.dgb) -ForegroundColor White
    Write-Host '  Keep 5001 / 14022 / 8090 PRIVATE - never forward them (local-only).' -ForegroundColor Red
    Write-Host '============================================================' -ForegroundColor Cyan

    # The summary above scrolls away, and an install with a snapshot runs for hours while
    # people walk off - so save the next steps where they will find them: the desktop.
    try {
        $desk = [Environment]::GetFolderPath('Desktop')
        if (-not $desk) { $desk = $DigiAssetDir }
        $ns = @(
            "DigiAsset for Windows - next steps   (installed $(Get-Date -Format 'yyyy-MM-dd HH:mm'), setup v$SCRIPT_VERSION)",
            '',
            '1. FORWARD PORTS ON YOUR ROUTER (needed to be verified and paid)',
            "   Forward to this PC: $(if ($localIp) { $localIp } else { 'run ipconfig, use the IPv4 Address' })",
            ("     TCP {0,-6} DigiAsset / IPFS hosting   REQUIRED" -f $ports.ipfs),
            ("     UDP {0,-6} DigiAsset / IPFS (QUIC)    recommended" -f $ports.ipfs),
            ("     TCP {0,-6} DigiByte peers             recommended" -f $ports.dgb),
            '   Never forward 5001, 14022, 14024 or 8090 - those stay private.',
            "   Port $($ports.ipfs) test at install: $(if ($reach -eq $true) { 'OPEN - nothing to do' } elseif ($reach -eq $false) { 'NOT reachable yet' } else { 'could not run' })",
            '',
            '2. BACK UP THE WALLET',
            '   Open the DigiByte wallet > File > Backup Wallet... and keep the copy off this PC.',
            '   Encrypting it (Settings > Encrypt Wallet) is optional - lose the passphrase and the coins are gone.',
            '',
            '3. EARNINGS',
            "   Payout address: $(if ($PayoutAddress) { $PayoutAddress } else { '(being created automatically within the hour)' })",
            "   $(if ($PayoutAddress -and -not $payoutLocal) { 'Paid to the address you gave - check that wallet.' } else { 'Paid into the DigiByte wallet on this PC.' })",
            '   Payments are tiny and only made when the pool treasury has funds.',
            '',
            '4. CHECK ON IT ANY TIME (Administrator PowerShell)',
            "   powershell -ExecutionPolicy Bypass -File $DigiAssetDir\monitor-node.ps1",
            '   Updates install themselves (every 6 hours and at boot).',
            '',
            '5. SETTINGS',
            "   $NodeConfig - edit it in Notepad; restart the node after.",
            "   Install log: $LogFile"
        )
        $nsFile = Join-Path $desk 'DigiAsset - next steps.txt'
        Set-Content -Path $nsFile -Value $ns -Encoding UTF8
        Write-Host ''
        Write-Host "These next steps are saved on your desktop: $nsFile" -ForegroundColor Green
    } catch { Log "  (could not save the next-steps file: $($_.Exception.Message))" 'WARN' }

    # Durable proof of completion (the window may close; this file + log line stay).
    Log "Install completed successfully (script v$SCRIPT_VERSION)." 'OK'
    try { Set-Content -Path (Join-Path $LogDir 'INSTALL-COMPLETE.txt') -Value ("DigiAsset for Windows install completed - script v$SCRIPT_VERSION - " + (Get-Date).ToString('s')) -Encoding ascii } catch {}

    # Pop the live status page on top of the summary so the user immediately sees
    # their node coming up. Last action of the install - purely informational.
    Open-WebConsole
}

# ---------------------------------------------------------------------------
#  LAUNCH-NODE MODE  (run by the node's logon task: wait for deps, supervise)
# ---------------------------------------------------------------------------
# Pause file for the login supervisor below. Anything that stops DigiByte or the
# node ON PURPOSE (the maintenance updater swapping binaries, make-snapshot.ps1
# archiving chain.db) creates it first and deletes it after, so the supervisor does
# not restart what was just stopped - a relaunched node mid-archive snapshots a
# live chain.db, and a relaunched exe mid-update locks the file being replaced.
# Older than 6h = left behind by a crashed run; ignored so it can't pause forever.
$SupervisorPause = Join-Path $DigiAssetDir 'supervisor.pause'
function Test-SupervisorPaused {
    if (-not (Test-Path $SupervisorPause)) { return $false }
    if (((Get-Date) - (Get-Item $SupervisorPause).LastWriteTime).TotalHours -lt 6) { return $true }
    Remove-Item $SupervisorPause -Force -ErrorAction SilentlyContinue
    Log 'launch-node: removed a stale supervisor.pause (older than 6h).' 'WARN'
    return $false
}
function Set-SupervisorPause([string]$why) {
    try { Set-Content -Path $SupervisorPause -Value "$(Get-Date -Format s) $why" -Encoding ASCII } catch {}
}
function Clear-SupervisorPause {
    Remove-Item $SupervisorPause -Force -ErrorAction SilentlyContinue
}

# The two apps the node depends on. Started at login and restarted if they exit
# (crash, or closed by accident) - stop-node.ps1 is the way to stop the stack.
# DigiByte counts as running as either the GUI wallet or the headless daemon the
# updater may have left; Start-DigiByteWallet swaps the latter for the GUI.
function Confirm-DependencyApps {
    if (-not (Test-ProcRunning 'digibyte-qt') -and -not (Test-ProcRunning 'digibyted')) {
        Log 'launch-node: DigiByte wallet is not running - starting it.' 'WARN'
        Start-DigiByteWallet | Out-Null
    } elseif ((Test-ProcRunning 'digibyted') -and -not (Test-ProcRunning 'digibyte-qt')) {
        # The SYSTEM updater restarts DigiByte headless (it can't open a window in
        # this session). We ARE the session, so swap back to the visible wallet
        # now rather than leaving it hidden until the next logon.
        Log 'launch-node: DigiByte is running headless (after an update) - switching to the wallet window.'
        Start-DigiByteWallet | Out-Null
    }
    if (-not (Test-ProcRunning 'IPFS Desktop')) {
        Log 'launch-node: IPFS Desktop is not running - starting it.' 'WARN'
        Start-IpfsDesktop | Out-Null
    }
}

function Invoke-LaunchNode {
    Ensure-Dir $LogDir
    Log "----- launch-node (script v$SCRIPT_VERSION) -----"
    Log "launch-node: exe=$NodeExe  workdir=$DigiAssetDir"
    if (-not (Test-Path $NodeExe)) { Log "launch-node: node exe NOT FOUND at $NodeExe - cannot start (re-run the installer or update-binaries.ps1)." 'ERROR'; return }

    # This task runs AS THE USER, so per-user paths + installs land in the right
    # profile. Ensure IPFS Desktop is installed and at least -IpfsDesktopVersion
    # (repairs a genuine loss and upgrades an old copy correctly, unlike the SYSTEM
    # maintenance task), then start it. A current install is a no-op here.
    if (-not (Test-IpfsDesktopInstalled)) { Log 'launch-node: IPFS Desktop not installed - installing now...' 'WARN' }
    if (-not (Test-ExternalKuboMode)) {
        try { Install-IpfsDesktop | Out-Null } catch { Log "launch-node: IPFS Desktop install/upgrade failed: $($_.Exception.Message)" 'WARN' }
    }
    # Again before launching, to catch a rule lost to an IPFS Desktop auto-update.
    # This task runs as the USER, not elevated, so New-NetFirewallRule may be denied -
    # it is best-effort here and the elevated installer/maintenance run is what
    # reliably repairs it. Never let a refused rule stop the node from starting.
    try { Add-IpfsFirewallRules } catch { Log "launch-node: firewall pre-authorization skipped: $($_.Exception.Message)" 'WARN' }

    # Bring the stack up in dependency order: the DigiByte wallet first (slowest -
    # it loads its block index before RPC answers), then IPFS Desktop, then - once
    # both answer - the node. The wallet's own logon task usually got there first;
    # this is the backstop for when it didn't fire or the wallet was closed.
    if (Test-SupervisorPaused) { Log "launch-node: supervisor paused ($((Get-Content $SupervisorPause -ErrorAction SilentlyContinue) -join ' ')) - waiting for it to clear before starting anything." 'WARN' }
    while (Test-SupervisorPaused) { Start-Sleep -Seconds 30 }
    Confirm-DependencyApps

    # Persistent supervisor for the whole logon session: every ~minute make sure
    # DigiByte, IPFS Desktop and the node are all running, and restart whichever is
    # not. The node's task has no execution-time limit, so we never permanently
    # give up (the old 8-try loop quit while a freshly-seeded wallet was still
    # verifying the chain and its RPC wasn't answering, and nothing restarted it
    # after). A seeded wallet can take a long time to VERIFY before RPC answers, so
    # the first node start waits patiently for both dependencies.
    $firstTime = $true
    $pauseLogged = $false
    while ($true) {
        if (Test-SupervisorPaused) {
            if (-not $pauseLogged) { Log "launch-node: supervisor paused ($((Get-Content $SupervisorPause -ErrorAction SilentlyContinue) -join ' ')) - not restarting anything." 'WARN'; $pauseLogged = $true }
            Start-Sleep -Seconds 30; continue
        }
        if ($pauseLogged) { Log 'launch-node: pause cleared - supervising again.' 'OK'; $pauseLogged = $false }

        Confirm-DependencyApps
        if (Test-ProcRunning 'DigiAssetWindows') { Start-Sleep -Seconds 60; continue }

        if ($firstTime) {
            Log 'launch-node: waiting for IPFS API (:5001) - IPFS Desktop can take a bit to boot...'
            if (-not (Wait-ForIpfs 600)) { Log 'launch-node: IPFS API not up after 10 min; starting node anyway (it retries internally).' 'WARN' }
            Log 'launch-node: waiting for DigiByte RPC (a seeded wallet may still be verifying the chain - this can take a while)...'
            if (-not (Wait-ForDigiByteRpc 1800)) { Log 'launch-node: DigiByte RPC not up after 30 min; starting node anyway.' 'WARN' }
            Ensure-DigiByteWallet   # create/load a wallet so the node has a payout address
            $firstTime = $false
        }
        if (Test-SupervisorPaused) { continue }   # paused while we waited on deps

        $t0 = Get-Date
        Log 'launch-node: starting node...'
        Start-Node | Out-Null
        Start-Sleep -Seconds 8
        $proc = Get-Process DigiAssetWindows -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($proc) {
            Log "launch-node: node started (PID $($proc.Id))." 'OK'
            # While the node runs, keep its dependencies alive too.
            while (Test-ProcRunning 'DigiAssetWindows') {
                Start-Sleep -Seconds 30
                if (-not (Test-SupervisorPaused)) { Confirm-DependencyApps }
            }
            Log ("launch-node: node exited after {0}s - re-checking deps and restarting." -f [int]((Get-Date)-$t0).TotalSeconds) 'WARN'
        } else {
            Log ("launch-node: node did not stay up ({0}s after launch). Run it in a window to see the error: {1}" -f [int]((Get-Date)-$t0).TotalSeconds, $NodeExe) 'WARN'
        }

        # Backoff + re-verify deps before restarting so a crashing node can't
        # tight-loop. Skipped while paused - the loop head handles that.
        Start-Sleep -Seconds 20
        if (Test-SupervisorPaused) { continue }
        Wait-ForIpfs 120 | Out-Null
        Wait-ForDigiByteRpc 300 | Out-Null
    }
}

# ---------------------------------------------------------------------------
#  REPAIR MODE  (a node installed before a fix: apply it now, change nothing else)
# ---------------------------------------------------------------------------
function Invoke-Repair {
    Ensure-Dir $LogDir
    Log "----- repair (script v$SCRIPT_VERSION) -----" 'STEP'
    Protect-InstallDirs   # incl. the admin-only maintenance folder and download folder
    if (-not (Test-Path $DgbConf)) { throw "$DgbConf not found - nothing to repair on this PC. Run the installer instead." }
    Repair-DigiByteLaunch
    Protect-SecretFile $NodeConfig
    Set-AppPins
    $fp = Set-NetworkFootprint
    Update-SelfScript | Out-Null   # the tasks run the fixed, admin-only script from now on
    if ($fp.ipfs -or $fp.dgb) { Restart-NodeServices $fp.ipfs $fp.dgb 'lighter network settings' }
    else { Confirm-NodeStack | Out-Null }
    Log 'Repair done.' 'OK'
    Write-Host ''
    Write-Host "  * You can now edit $DgbConf and $NodeConfig in a normal Notepad." -ForegroundColor White
    Write-Host "  * DigiByte opens $DgbData however it is started. If it is open now, close it" -ForegroundColor White
    Write-Host '    (File > Exit) and start it again from the desktop shortcut.' -ForegroundColor White
    Write-Host '  * DigiByte, IPFS Desktop and the node are in Start > DigiAsset for Windows; on Windows 11' -ForegroundColor White
    Write-Host '    they are pinned to the taskbar after you sign out and back in.' -ForegroundColor White
    Write-Host '  * IPFS and DigiByte keep fewer connections open (IPFS 32-64, DigiByte 32) and DigiByte uploads' -ForegroundColor White
    Write-Host '    at most 5 GB a day of old blocks - easier on a home router, a slow line and an old PC.' -ForegroundColor White
}

# ---------------------------------------------------------------------------
#  SET PORTS MODE  (change the IPFS swarm / DigiByte P2P port everywhere)
# ---------------------------------------------------------------------------
function Invoke-SetPorts {
    Ensure-Dir $LogDir; Initialize-Tmp
    Log "----- set ports (script v$SCRIPT_VERSION) -----" 'STEP'
    if (-not (Test-Path $NodeConfig) -or -not (Test-Path $DgbConf)) { throw 'No DigiAsset for Windows install found on this PC - run the installer first.' }
    $cur = Get-NodePorts
    $ipfs = $IpfsPort; $dgb = $DigiBytePort
    if (-not $ipfs -and -not $dgb) {
        if (-not [Environment]::UserInteractive) { throw 'Say which port to change: -IpfsPort <n> and/or -DigiBytePort <n>.' }
        Write-Host ''
        Write-Host "  Current ports:  IPFS / DigiAsset $($cur.ipfs) (TCP+UDP)   DigiByte $($cur.dgb) (TCP)" -ForegroundColor Cyan
        Write-Host '  Change them when another node behind the same router already uses these.' -ForegroundColor Gray
        $a = Read-Host "  New IPFS port   (Enter keeps $($cur.ipfs))"
        $b = Read-Host "  New DigiByte port (Enter keeps $($cur.dgb))"
        if ("$a".Trim()) { $ipfs = [int]"$a".Trim() }
        if ("$b".Trim()) { $dgb  = [int]"$b".Trim() }
        if (-not $ipfs -and -not $dgb) { Log 'Nothing changed.' 'OK'; return }
    }
    Set-NodePorts $ipfs $dgb   # restarts (and confirms) what reads a changed port
    if (-not (Test-ProcRunning 'DigiAssetWindows') -or -not (Test-IpfsUp) -or (Get-DigiByteState) -ne 'ready') { Confirm-NodeStack | Out-Null }
    $p = Get-NodePorts
    $ip = Get-LocalIPv4
    Write-Host ''
    Write-Host '  Now forward these on your router to this PC' -ForegroundColor Cyan -NoNewline
    Write-Host $(if ($ip) { " ($ip):" } else { ' (ipconfig shows its IPv4 Address):' }) -ForegroundColor Cyan
    Write-Host ("     TCP + UDP {0,-6} DigiAsset / IPFS   (REQUIRED - how the pool verifies + pays you)" -f $p.ipfs) -ForegroundColor White
    Write-Host ("     TCP       {0,-6} DigiByte peers     (recommended)" -f $p.dgb) -ForegroundColor White
    Write-Host '  and remove the forwards for the old ports if they pointed at this PC.' -ForegroundColor Gray
    Write-Host '  Once the node is back, press [P] in its window to check the ports from outside.' -ForegroundColor Gray
}

# ---------------------------------------------------------------------------
#  SERVICE MODE  (update + health + aggressive self-heal, non-interactive)
# ---------------------------------------------------------------------------
function Invoke-Service {
    Ensure-Dir $LogDir
    Log "----- maintenance run (script v$SCRIPT_VERSION) -----"
    if (-not (Test-Admin)) { Log 'not elevated - some update/heal actions may fail (this normally runs as SYSTEM).' 'WARN' }
    # Locks what SYSTEM runs or trusts (first 2.46 run: migrates an older install -
    # see Protect-InstallDirs), then clears the admin-only download folder of
    # anything a previous run left behind.
    Protect-InstallDirs
    if ($Tmp -eq $SysTmp) { Get-ChildItem -LiteralPath $Tmp -Force -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue }
    $state = Read-State
    $problems = @()

    # --- 1. Keep this script current for next time -------------------------
    Update-SelfScript | Out-Null

    # --- 2. Prerequisites (independent of the user session) ----------------
    try { Ensure-VCRuntime } catch { $problems += "VC++ runtime: $($_.Exception.Message)"; Log $problems[-1] 'WARN' }
    Ensure-Firewall
    # Defaults newer than this node's install: RPC allow-list and the companion
    # tools. Config first, so a node restarted by the update below picks it up.
    try { Update-NodeToolRpc } catch { Log "config.cfg top-up skipped: $($_.Exception.Message)" 'WARN' }
    Update-NodeTools

    # Start-up after reboot: logon tasks present + enabled, and auto-login on for
    # the user they belong to. A missing task is a real fault (alert); auto-login
    # off is the operator's call, so it is a warning in every run's log.
    $problems += @(Repair-StartupTasks $state)
    if ("$($state.startOnLogon)" -ne 'False') {
        $al = Get-AutologonStatus $state.user
        if ($al.Enabled) { Log "auto-login: on ($($al.User))." 'OK' }
        else { Log "auto-login: $($al.Problem) Set it up with Sysinternals Autologon or re-run the installer." 'WARN' }
    }

    # --- 3. Binary updates. Applied now; the GUI apps pick them up at the
    #        next login/reboot (with Autologon that's automatic). ------------
    # DigiByte Core (wallet) binaries.
    try {
        $latest = Get-DigiByteLatestTag
        if ($latest -and (Test-Newer $latest $state.digibyte)) {
            Log "DigiByte update: $($state.digibyte) -> $latest" 'STEP'
            # Pause the login supervisor so it doesn't relaunch the wallet onto the
            # files being replaced; cleared as soon as DigiByte is back up.
            Set-SupervisorPause "maintenance: updating DigiByte to $latest"
            try {
                # Wallets first (upgrade notes, step 2). The update only replaces program
                # files, so a failed backup is a warning rather than a reason to stay on an
                # old release - skipping could leave the node short of a required upgrade.
                if (-not (Backup-DigiByteWallets "before-$latest")) {
                    Log '  continuing the update without a complete wallet backup (wallet files are not touched by it).' 'WARN'
                }
                Stop-DigiByteGracefully
                Install-DigiByteBinaries (Resolve-DigiByteAsset $latest)
                $state.digibyte = $latest.TrimStart('v'); Write-State $state
                # Restart the headless daemon NOW so the node isn't left with no wallet/
                # RPC (a SYSTEM task can't open a window in the user's session). The
                # login supervisor swaps it for the GUI wallet once the pause clears
                # (Start-DigiByteWallet stops this daemon first - no datadir-lock conflict).
                Start-DigiByte | Out-Null
                Log "  DigiByte daemon restarted after update." 'OK'
            } finally { Clear-SupervisorPause }
        }
    } catch { $problems += "DigiByte update failed: $($_.Exception.Message)"; Log $problems[-1] 'ERROR' }

    # DigiAsset node exe (+ pool server exe on a pool box - same release).
    try {
        $latest = Get-DigiAssetLatestTag
        # Installed = the newer of versions.json and .installed-tag, so a manual
        # update-node.ps1 / update-binaries.ps1 run is not undone or repeated here.
        $installed = Get-InstalledDigiAssetTag
        if ($latest -and -not (ConvertTo-ReleaseTag $latest)) { Log "DigiAsset: latest release tag '$latest' is not a release tag - not updating." 'WARN' }
        elseif ($latest -and (Test-Newer $latest $installed)) {
            Log "DigiAsset update: $installed -> $latest" 'STEP'
            # Without the pause the supervisor relaunched the OLD exe seconds after
            # Stop-NodeGracefully, and the swap then failed on the locked file.
            Set-SupervisorPause "maintenance: updating DigiAsset to $latest"
            try {
                Install-DigiAsset $latest
                Update-PoolServer $latest   # no-op unless DigiAssetPoolServer.exe is deployed
                Set-InstalledDigiAssetTag $latest
                $state = Read-State
            } finally { Clear-SupervisorPause }
        } elseif ($installed -and $state.digiasset -ne $installed) {
            Set-InstalledDigiAssetTag $installed   # bring the two markers back in step
            $state = Read-State
        }
    } catch { $problems += "DigiAsset update failed: $($_.Exception.Message)"; Log $problems[-1] 'ERROR' }

    # IPFS Desktop self-updates (Electron autoupdater). It's a PER-USER install, so
    # a running process or a copy in ANY user profile counts as present. This SYSTEM
    # task must NOT reinstall from its own (SYSTEM) profile path - that churns a
    # useless reinstall every cycle. Genuine repair happens in the user's logon
    # launcher (Invoke-LaunchNode), which runs in the correct profile.
    if (Test-IpfsDesktopInstalled) { Log 'IPFS Desktop present.' 'OK' }
    else { Log 'IPFS Desktop not found in any user profile - will be restored at next logon.' 'WARN' }

    # --- 4. Reinstall missing binaries (the GUI apps relaunch at next login) -
    if (-not (Test-Path (Get-Digibyted))) {
        Log 'DigiByte binaries missing - reinstalling.' 'WARN'
        try { Install-DigiByteBinaries (Resolve-DigiByteAsset "v$($state.digibyte)") } catch { $problems += "DigiByte reinstall failed: $($_.Exception.Message)" }
    }
    if (-not (Test-Path $NodeExe)) {
        Log 'DigiAssetWindows.exe missing - reinstalling.' 'WARN'
        try { Install-DigiAsset } catch { $problems += "DigiAsset reinstall failed: $($_.Exception.Message)" }
    }

    # --- 5. Health check (report only). These are GUI apps in the USER
    #        session, so they auto-start at logon - a SYSTEM task can't launch
    #        them into your desktop. A maintenance run before login will show
    #        them "not running", which is normal; Autologon makes boot -> login
    #        automatic. Real problems (missing binaries / failed updates) alert. -
    $prog = Get-DigiByteProgress
    if ($null -ne $prog) { Log ('DigiByte wallet: running, sync {0:P1}' -f $prog) 'OK'; Ensure-DigiByteWallet; Repair-PayoutAddress }
    elseif (Test-ProcRunning 'digibyte-qt') { Log 'DigiByte wallet running (RPC not up yet - still starting/syncing).' 'WARN' }
    else { Log 'DigiByte wallet not running - starts when you log in (see Autologon).' 'WARN' }

    if (Test-IpfsUp) { Log 'IPFS Desktop: API responding on 5001.' 'OK' }
    elseif (Test-ProcRunning 'IPFS Desktop') { Log 'IPFS Desktop running (API not up yet).' 'WARN' }
    else { Log 'IPFS Desktop not running - starts when you log in.' 'WARN' }

    if (Test-ProcRunning 'DigiAssetWindows') { Log 'DigiAsset node: running.' 'OK' }
    else { Log 'DigiAsset node not running - starts when you log in.' 'WARN' }

    # Pool server (only on a pool box).
    if (Test-Path $PoolExe) {
        if (Test-ProcRunning 'DigiAssetPoolServer') { Log 'Pool server: running.' 'OK' }
        else { Log 'Pool server installed but not running - start it (start-digistamp.ps1).' 'WARN' }
    }

    $reach = Test-IpfsPortOpen
    if ($reach -eq $false) { Log "Port $((Get-NodePorts).ipfs) not reachable from the internet - forward TCP $((Get-NodePorts).ipfs) on your router." 'WARN' }

    # --- 4. Escalate only if something is still broken ---------------------
    if ($problems.Count -gt 0) {
        Alert (($problems | Select-Object -Unique) -join "`n")
    } else {
        Log 'all components healthy.' 'OK'
    }
}

# ---------------------------------------------------------------------------
#  Entry point
# ---------------------------------------------------------------------------
# FIRST THING: make sure we are elevated. Install writes to C:\, installs
# services, and registers scheduled tasks + firewall rules - all need admin.
# Service mode runs as SYSTEM from the scheduled task, so it is already elevated
# (this guard only ever triggers for a manual, non-admin Install).
if ($Mode -in 'Install','Repair','SetPorts' -and -not (Test-Admin)) {
    if ($PSCommandPath) {
        Write-Host 'This installer needs Administrator rights - approve the UAC prompt that appears...' -ForegroundColor Yellow
        # Relaunch elevated, forwarding every argument the user actually passed.
        $fwd = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $PSCommandPath))
        foreach ($k in $PSBoundParameters.Keys) {
            $val = $PSBoundParameters[$k]
            if ($val -is [System.Management.Automation.SwitchParameter]) { if ($val.IsPresent) { $fwd += "-$k" } }
            else { $fwd += "-$k"; $fwd += ('"{0}"' -f $val) }
        }
        try { Start-Process powershell.exe -Verb RunAs -ArgumentList $fwd; exit 0 }
        catch { Write-Host 'Could not elevate. Right-click PowerShell, choose "Run as administrator", then run the one-line installer again.' -ForegroundColor Red; exit 1 }
    }
    Write-Host 'Administrator rights are required. Open PowerShell as administrator (right-click > Run as administrator) and run the one-line installer again.' -ForegroundColor Red
    exit 1
}

Initialize-DigiByteDataDir   # an adopted chain folder (Use-ExistingDigiByte), for every mode
try {
    switch ($Mode) {
        'Check'      { Invoke-Check }
        'Service'    { Invoke-Service }
        'LaunchNode' { Invoke-LaunchNode }
        'Repair'     { Invoke-Repair }
        'SetPorts'   { Invoke-SetPorts }
        default      { Invoke-Install }
    }
    # The self-elevated install runs in its own window that would otherwise close the
    # instant the script ends. It used to close on a 60 s timer, but an install with a
    # snapshot runs for hours and people walk away - they came back to a closed window
    # and had lost the router-port and wallet-backup steps. Wait for Enter instead (the
    # steps are also saved to the desktop, so closing it loses nothing).
    if ($Mode -in 'Install','Repair','SetPorts' -and [Environment]::UserInteractive) {
        try {
            Write-Host ''
            Read-Host '  All done. Press Enter to close this window' | Out-Null
        } catch {
            # No interactive console (piped/redirected host): nothing to hold open.
        }
    }
} catch {
    Log ("FATAL: $($_.Exception.Message)") 'ERROR'
    if ($Mode -eq 'Service') { Alert "maintenance run failed: $($_.Exception.Message)" }
    elseif ($Mode -in 'Install','Repair','SetPorts') {
        Write-Host "`nSomething went wrong: $($_.Exception.Message)" -ForegroundColor Red
        Write-Host "See $LogFile" -ForegroundColor Gray
        Write-Host 'Fix what the message says (for a download error: check the internet connection,' -ForegroundColor White
        Write-Host 'proxy or antivirus), then run the same one-liner again - re-running is safe and' -ForegroundColor White
        Write-Host 'skips everything that is already done.' -ForegroundColor White
        if ([Environment]::UserInteractive) { try { Read-Host 'Press Enter to close' | Out-Null } catch {} }
    }
    exit 1
}
