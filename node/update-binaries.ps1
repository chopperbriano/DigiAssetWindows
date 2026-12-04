<#
.SYNOPSIS
    Update the DigiAsset binaries to the latest GitHub release in ONE step:
    download the newest DigiAssetWindows.exe (+ cli, + optionally the pool server)
    from the repo's Releases, stop the running app, copy the new exe in, restart.

.DESCRIPTION
    Pulls from https://github.com/chopperbriano/DigiAssetWindows/releases/latest by
    default. The node's built-in maintenance task already auto-updates on a schedule;
    this is for updating on demand (and for the pool exe, which isn't auto-updated).

    Only a release whose SHA256SUMS.sig verifies against the release key is used,
    whose signed SHA256SUMS names that same release ("# release <tag>"), and that
    is not older than the release installed here (rollback protection).

.PARAMETER DigiAssetDir  Where the exes live (default C:\DigiAssetWindows).
.PARAMETER IncludePool   Also update DigiAssetPoolServer.exe (auto-on if it's already there).
.PARAMETER FromBuild     Use locally-built exes in .\build instead of GitHub.
.PARAMETER Build         With -FromBuild, run the cmake Release build first.
.PARAMETER Force         Reinstall even if already on the latest release (never an OLDER one).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\update-binaries.ps1               # pull latest release
    powershell -ExecutionPolicy Bypass -File .\update-binaries.ps1 -IncludePool  # + pool server
    powershell -ExecutionPolicy Bypass -File .\update-binaries.ps1 -FromBuild -Build
#>
[CmdletBinding()]
param(
    [string]$DigiAssetDir = 'C:\DigiAssetWindows',
    [switch]$IncludePool,
    [switch]$FromBuild,
    [switch]$Build,
    [switch]$Force,                 # reinstall even if already on the latest release
    [string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ScriptVersion = '2.7.0'
# A real Windows .exe starts with 'MZ'. Reject a truncated download or an HTML
# error body before we overwrite a working binary with garbage.
function Test-ValidExe($path) {
    if (-not (Test-Path $path)) { return $false }
    if ((Get-Item $path).Length -lt 100000) { return $false }   # our exes are >300 KB
    try { $fs = [IO.File]::OpenRead($path); $b0 = $fs.ReadByte(); $b1 = $fs.ReadByte(); $fs.Close() } catch { return $false }
    return ($b0 -eq 0x4D -and $b1 -eq 0x5A)   # 'M','Z'
}
$Supervisors = @('DigiStampNode','DigiStampMaintenance')
$Repo     = 'chopperbriano/DigiAssetWindows'
# Release signing key, public half (tools/release-key.ps1). A release is only
# installed if its SHA256SUMS.sig verifies against it - same rule as setup.
$ReleasePublicKey = '<RSAKeyValue><Modulus>s/xQsmSkcWTLaVt7oz71hZYUeNQNEGw83gMh502QSS9ULT8wU7sNTfj32Bb4KaWZTrjg2Mz4lTUbexeV/3/A7OX/MRRrSHbOksP0uvdMgfMZUveTG+pFc9PTOvMEvT4OUOYX+Et4GDlYhoZL6Xo/bI4I9fb8Hssi/AIE/ifzmzq1Wjob/+Q/8/940ehZo5MYY35Q9MNiHyTogprjlVo2uMIYH8h3ZJFLXpJArM58NRGxTwS/HeAA62nQGxeXd+Z+3pyJeZDZy08IrrOcJxrIKgFY+/vdeJF4DtZg+roEz2k8jxBQG9IuN25lQN68rz66qmzIlfhCeO1DodVprgFQKg5VoZ7O6JnzjHb1Zz/z7w+3uh/JltSBUoWL10rLAigT92Wyg5U/7ZYQzoaypWkIm65au4MeDhj0bl3TfLIuX+vb3Q5VQ82WJHkc416BpjzpqSxm1EmGaDj6NyAm9hmY83xs+poRtBP6TgF9XreDXPfTWiD9xsYbyWJgC6Qsm4+F</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>'
# A signed SHA256SUMS without a "# release <tag>" line is only accepted for a
# release up to this one (the last published before the line existed) - see setup.
$LastUntaggedRelease = 'v0.3.3-win.155'
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $RepoRoot 'build'

# Elevate: writing into C:\DigiAssetWindows and stopping processes may need admin.
# Every parameter given is passed on (an earlier version dropped -Force).
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        $a = @('-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $PSCommandPath))
        foreach ($k in $PSBoundParameters.Keys) {
            $v = $PSBoundParameters[$k]
            if ($v -is [System.Management.Automation.SwitchParameter]) { if ($v.IsPresent) { $a += "-$k" } }
            else { $a += "-$k"; $a += ('"{0}"' -f $v) }
        }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $a
        return
    } else { throw 'Run this in an elevated (Administrator) PowerShell.' }
}

# --- Shared with setup-digiasset.ps1 (keep in step) ---------------------------
$TrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
$WriteMask = [int64](0x2 -bor 0x4 -bor 0x10 -bor 0x40 -bor 0x100 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000)
function Test-PathAdminOnly([string]$path) {
    try {
        $acl = Get-Acl -LiteralPath $path -ErrorAction Stop
        if ($TrustedSids -notcontains $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value) { return $false }
        foreach ($r in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
            if ($r.AccessControlType -ne 'Allow') { continue }
            if ($r.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
            if ($TrustedSids -contains $r.IdentityReference.Value) { continue }
            if (([int64]$r.FileSystemRights) -band $WriteMask) { return $false }
        }
        return $true
    } catch { return $false }
}
# Delete without following junctions (5.1's Remove-Item -Recurse follows them).
function Remove-TreeSafe([string]$path) {
    $it = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
    if (-not $it) { return }
    if ($it.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        if ($it.PSIsContainer) { [IO.Directory]::Delete($it.FullName) } else { [IO.File]::Delete($it.FullName) }
        return
    }
    if ($it.PSIsContainer) {
        foreach ($c in @(Get-ChildItem -LiteralPath $it.FullName -Force -ErrorAction SilentlyContinue)) { Remove-TreeSafe $c.FullName }
        [IO.Directory]::Delete($it.FullName)
    } else { Remove-Item -LiteralPath $it.FullName -Force }
}
# SYSTEM + Administrators full control, Users read/execute, no inheritance.
function Lock-AdminFile([string]$file) {
    icacls $file /inheritance:r /grant:r '*S-1-5-18:(F)' '*S-1-5-32-544:(F)' '*S-1-5-32-545:(RX)' 2>&1 | Out-Null
    try {
        foreach ($r in (Get-Acl -LiteralPath $file).GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])) {
            if ($r.AccessControlType -eq 'Allow' -and @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-32-545') -notcontains $r.IdentityReference.Value) { icacls $file /remove:g "*$($r.IdentityReference.Value)" 2>&1 | Out-Null }
        }
    } catch {}
    icacls $file /setowner '*S-1-5-32-544' 2>&1 | Out-Null
}
function ConvertTo-ReleaseTag($tag) {
    if ("$tag".Trim() -match '^v?(\d+(?:\.\d+){1,3})-win\.(\d+)$') { return [pscustomobject]@{ Semver = [version]$Matches[1]; Win = [int]$Matches[2] } }
    return $null
}
function Compare-ReleaseTag($a, $b) {
    $x = ConvertTo-ReleaseTag $a; $y = ConvertTo-ReleaseTag $b
    if (-not $x -or -not $y) { return $null }
    if ($x.Semver -ne $y.Semver) { return [Math]::Sign($x.Semver.CompareTo($y.Semver)) }
    return [Math]::Sign($x.Win.CompareTo($y.Win))
}
function Get-NewerTag($a, $b) {
    $c = Compare-ReleaseTag $a $b
    if ($null -ne $c) { if ($c -ge 0) { return "$a".Trim() } else { return "$b".Trim() } }
    if (ConvertTo-ReleaseTag $a) { return "$a".Trim() }
    if (ConvertTo-ReleaseTag $b) { return "$b".Trim() }
    if ("$a".Trim()) { return "$a".Trim() }
    return "$b".Trim()
}
# Installed release: the newer of setup's state\versions.json 'digiasset' and .installed-tag.
$StateFile = Join-Path $DigiAssetDir 'state\versions.json'
$tagFile   = Join-Path $DigiAssetDir '.installed-tag'
function Get-InstalledTag {
    $a = ''; $b = ''
    try { if (Test-Path -LiteralPath $StateFile) { $a = "$((Get-Content -LiteralPath $StateFile -Raw | ConvertFrom-Json).digiasset)" } } catch {}
    try { if (Test-Path -LiteralPath $tagFile) { $b = "$(Get-Content -LiteralPath $tagFile -Raw)".Trim() } } catch {}
    return (Get-NewerTag $a $b)
}
# Record it in both, so setup's maintenance task sees this update too.
function Set-InstalledTag([string]$tag) {
    try {
        if (Test-Path -LiteralPath $tagFile) { Remove-Item -LiteralPath $tagFile -Force }   # a fresh file: no stale ACL or link
        [IO.File]::WriteAllText($tagFile, "$tag`r`n", (New-Object Text.ASCIIEncoding))
        Lock-AdminFile $tagFile
    } catch { Write-Host "  (could not write ${tagFile}: $($_.Exception.Message))" -ForegroundColor Yellow }
    try {
        if (Test-Path -LiteralPath $StateFile) {
            $j = Get-Content -LiteralPath $StateFile -Raw | ConvertFrom-Json
            $j | Add-Member -NotePropertyName digiasset -NotePropertyValue $tag -Force
            ($j | ConvertTo-Json) | Set-Content -LiteralPath $StateFile -Encoding UTF8
        }
    } catch { Write-Host "  (could not update ${StateFile}: $($_.Exception.Message))" -ForegroundColor Yellow }
}
# Verify + parse SHA256SUMS from the SAME bytes. Returns @{ Error; Hashes; TagLine }.
function Test-SignedSums([byte[]]$sumsBytes, [string]$sigText, [string]$tag) {
    $r = @{ Error = ''; Hashes = @{}; TagLine = '' }
    $ok = $false
    try {
        $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
        $rsa.PersistKeyInCsp = $false
        $rsa.FromXmlString($ReleasePublicKey)
        $ok = [bool]$rsa.VerifyData($sumsBytes, 'SHA256', [Convert]::FromBase64String($sigText.Trim()))
    } catch {}
    if (-not $ok) { $r.Error = 'the release signature does NOT verify against the release key - it may have been tampered with'; return $r }
    foreach ($line in ([Text.Encoding]::UTF8.GetString($sumsBytes) -split "`r?`n")) {
        if (-not $r.TagLine -and $line -match '^#\s*release\s+(\S+)\s*$') { $r.TagLine = $Matches[1]; continue }
        if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(\S.*?)\s*$') { $r.Hashes[$Matches[2]] = $Matches[1].ToLower() }
    }
    if ($r.TagLine) {
        if ($r.TagLine -ne $tag) { $r.Error = "the signed SHA256SUMS belongs to release $($r.TagLine), not $tag"; return $r }
    } else {
        $c = Compare-ReleaseTag $tag $LastUntaggedRelease
        if ($null -eq $c -or $c -gt 0) { $r.Error = "the signed SHA256SUMS has no '# release' line, which every release after $LastUntaggedRelease has"; return $r }
    }
    if ($r.Hashes.Count -eq 0) { $r.Error = 'the signed SHA256SUMS is empty' }
    return $r
}
# Clean node shutdown over its JSON-RPC (what `DigiAssetWindows-cli shutdown` sends),
# instead of running the cli from the node folder, which the node's user can write to.
function Invoke-NodeShutdownRpc {
    $c = @{}
    $cfgPath = Join-Path $DigiAssetDir 'config.cfg'
    if (Test-Path $cfgPath) { foreach ($l in Get-Content $cfgPath) { $t = $l.Trim(); if ($t -and -not $t.StartsWith('#')) { $i = $t.IndexOf('='); if ($i -gt 0) { $c[$t.Substring(0, $i).Trim()] = $t.Substring($i + 1).Trim() } } } }
    if (-not $c['rpcuser']) { return 'no rpcuser in config.cfg' }
    $port = 14024; if ($c['rpcassetport']) { try { $port = [int]$c['rpcassetport'] } catch {} }
    $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes("$($c['rpcuser']):$($c['rpcpassword'])"))
    try {
        $r = Invoke-RestMethod -Uri "http://127.0.0.1:$port/" -Method Post -ContentType 'application/json' -Headers @{ Authorization = "Basic $b64" } `
                -TimeoutSec 60 -Body '{"jsonrpc":"1.0","id":"stop","method":"shutdown","params":[]}' -UserAgent 'DigiAssetWindows-scripts'
        return "$($r.result)"
    } catch { return $_.Exception.Message }
}
# -----------------------------------------------------------------------------

Write-Host "=== Update DigiAsset binaries  (v$ScriptVersion) ===" -ForegroundColor Cyan
if (-not (Test-Path $DigiAssetDir)) { New-Item -ItemType Directory -Force -Path $DigiAssetDir | Out-Null }
# Downloads: setup's admin-only folder when it exists (setup 2.46+), else this
# administrator's own %TEMP%. Either way each file is checked again once it is in
# place, before anything runs it.
$sysDir = Join-Path $DigiAssetDir 'maintenance'
$Tmp = if ((Test-Path -LiteralPath $sysDir) -and (Test-PathAdminOnly $sysDir)) { Join-Path $sysDir 'tmp\update-binaries' } else { Join-Path $env:TEMP 'digiasset-update' }
Remove-TreeSafe $Tmp
New-Item -ItemType Directory -Force -Path $Tmp | Out-Null

# Optional local build (only relevant with -FromBuild).
if ($FromBuild -and $Build) {
    Write-Host "Building ($Config)..." -ForegroundColor Cyan
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) {
        $vs = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if (Test-Path $vs) { $cmake = $vs }
    }
    if (-not $cmake) { throw 'cmake not found. Open a Developer PowerShell (or install CMake) and re-run.' }
    & $cmake --build $BuildDir --config $Config --target DigiAssetWindows DigiAssetWindows-cli DigiAssetPoolServer
    if ($LASTEXITCODE -ne 0) { throw "build failed (exit $LASTEXITCODE)." }
    Write-Host "Build OK." -ForegroundColor Green
}

$tag = ''
$installed = Get-InstalledTag
if ($FromBuild) {
    Write-Host "Source: local build ($BuildDir, $Config)" -ForegroundColor Gray
} else {
    try { $tag = "$((Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'digiasset-updater' } -TimeoutSec 20).tag_name)".Trim() } catch {}
    # The tag is what the signed SHA256SUMS is checked against, so no tag, no update.
    if (-not (ConvertTo-ReleaseTag $tag)) { Write-Host "NOT UPDATING: could not read the latest release tag from GitHub ('$tag') - try again later." -ForegroundColor Red; return }
    Write-Host "Source: GitHub release $tag  (installed: $(if ($installed) { $installed } else { 'unknown' }))" -ForegroundColor Gray
}
Write-Host "Target: $DigiAssetDir`n" -ForegroundColor Gray

# The release's SHA256SUMS, fetched once for the whole run from the tag read
# above (not releases/latest, so sums and files are one release), and only
# accepted if SHA256SUMS.sig verifies against $ReleasePublicKey and names this
# release. Anything that fails stops the update: an unverified exe never replaces
# a working one.
$script:ReleaseSums = $null
$script:ReleaseBase = "https://github.com/$Repo/releases/download/$tag"
function Get-ReleaseChecksums {
    if ($script:ReleaseSums) { return $script:ReleaseSums }
    $out = Join-Path $Tmp 'SHA256SUMS'
    $sig = "$out.sig"
    try {
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS" -OutFile $out -UseBasicParsing -TimeoutSec 60
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS.sig" -OutFile $sig -UseBasicParsing -TimeoutSec 60
    } catch { throw "this release has no signed SHA256SUMS ($($_.Exception.Message)) - not updating" }
    $p = Test-SignedSums ([IO.File]::ReadAllBytes($out)) ([IO.File]::ReadAllText($sig)) $tag
    if ($p.Error) { throw "$($p.Error). Not updating." }
    Write-Host "  release signature verified$(if ($p.TagLine) { " (signed for $tag)" })" -ForegroundColor Green
    $script:ReleaseSums = $p.Hashes
    return $p.Hashes
}

# Refresh the :8090 web console (the web\ folder next to the exe). From a local
# build we copy the repo's web\; from a release we download web.zip. Must run
# BEFORE the node restarts, since the server picks its web root at startup.
# Unpacked in $Tmp and copied in; the old web\ is removed without following links.
function Update-WebConsole {
    $dest = Join-Path $DigiAssetDir 'web'
    try {
        if ($FromBuild) {
            $srcWeb = Join-Path $RepoRoot 'web'
            if (-not (Test-Path (Join-Path $srcWeb 'index.html'))) { return }
        } else {
            $zip = Join-Path $Tmp 'web.zip'
            $sums = Get-ReleaseChecksums
            if (-not $sums.ContainsKey('web.zip')) { Write-Host "  (web.zip not in this release - keeping existing web console)" -ForegroundColor DarkGray; return }
            try { Invoke-WebRequest "$script:ReleaseBase/web.zip" -OutFile $zip -UseBasicParsing -TimeoutSec 120 }
            catch { Write-Host "  (web.zip download failed - keeping existing web console)" -ForegroundColor DarkGray; return }
            if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLower() -ne $sums['web.zip']) {
                Write-Host "  (web.zip failed its signed checksum - keeping existing web console)" -ForegroundColor Yellow; return
            }
            $stage = Join-Path $Tmp 'web-stage'
            Remove-TreeSafe $stage
            Expand-Archive -Path $zip -DestinationPath $stage -Force   # zip has a top-level web\ folder
            $srcWeb = Join-Path $stage 'web'
            if (-not (Test-Path (Join-Path $srcWeb 'index.html'))) { Write-Host '  (web.zip has no web\index.html - keeping existing web console)' -ForegroundColor Yellow; return }
        }
        if (Test-Path -LiteralPath $dest) {
            $d = Get-Item -LiteralPath $dest -Force
            if ($d.Attributes -band [IO.FileAttributes]::ReparsePoint) { Remove-TreeSafe $dest }
            else { foreach ($c in @(Get-ChildItem -LiteralPath $dest -Force)) { Remove-TreeSafe $c.FullName } }   # keeps web\'s own (admin-only) ACL
        }
        if (-not (Test-Path -LiteralPath $dest)) { New-Item -ItemType Directory -Path $dest | Out-Null }
        Copy-Item -Path (Join-Path $srcWeb '*') -Destination $dest -Recurse -Force
        Write-Host "  + web console (from $(if ($FromBuild) { 'build' } else { 'release' }))" -ForegroundColor Green
    } catch { Write-Host "  (web console refresh skipped: $($_.Exception.Message))" -ForegroundColor Yellow }
}

# Rollback protection + already-up-to-date fast path: skip the download + node
# restart if the installed release (the newer of setup's state\versions.json and
# .installed-tag) is this one. -Force reinstalls the same release; an OLDER release
# is never installed. The web console is still refreshed: a box can have current
# exes and a stale web\ (see the note at Update-WebConsole's call below).
if (-not $FromBuild) {
    $cmp = Compare-ReleaseTag $tag $installed
    if ($cmp -eq -1) {
        Write-Host "NOT UPDATING: the latest release $tag is OLDER than the installed $installed." -ForegroundColor Red
        return
    }
    if ($cmp -eq 0 -and -not $Force) {
        Write-Host "Already on the latest release ($tag) - checking the web console is current..." -ForegroundColor Green
        try { $null = Get-ReleaseChecksums; Update-WebConsole } catch { Write-Host "  (web console not refreshed: $($_.Exception.Message))" -ForegroundColor Yellow }
        Write-Host "(Use -Force to reinstall the binaries anyway.)" -ForegroundColor Gray
        return
    }
}

# node + cli always; pool if asked or already present (so node boxes don't get it).
$wantPool = $IncludePool -or (Test-Path (Join-Path $DigiAssetDir 'DigiAssetPoolServer.exe'))
$items = @(
    @{ name = 'DigiAssetWindows.exe';     buildSub = 'src';  proc = 'DigiAssetWindows';    restart = $true;  want = $true     },
    @{ name = 'DigiAssetWindows-cli.exe'; buildSub = 'cli';  proc = $null;                 restart = $false; want = $true     },
    @{ name = 'DigiAssetPoolServer.exe';  buildSub = 'pool'; proc = 'DigiAssetPoolServer'; restart = $true;  want = $wantPool }
)

# Check the release signature up front, before anything is stopped or paused.
if (-not $FromBuild) {
    try { $null = Get-ReleaseChecksums }
    catch { Write-Host "NOT UPDATING: $($_.Exception.Message)" -ForegroundColor Red; return }
}

# Resolve the new exe (download from the release, or the local build path).
function Get-SourceExe($item) {
    if ($FromBuild) {
        $p = Join-Path $BuildDir "$($item.buildSub)\$Config\$($item.name)"
        if (Test-Path $p) { return $p } else { return $null }
    }
    $sums = Get-ReleaseChecksums
    if (-not $sums.ContainsKey($item.name)) { Write-Host "  $($item.name) is not in the signed SHA256SUMS - skipped" -ForegroundColor Yellow; return $null }
    $url = "$script:ReleaseBase/$($item.name)"
    $out = Join-Path $Tmp $item.name
    for ($i = 1; $i -le 3; $i++) {
        try {
            Invoke-WebRequest -Uri $url -OutFile $out -UseBasicParsing -TimeoutSec 180
            # Verify it's a real exe (not a truncated download or an HTML/error
            # body) BEFORE we let it overwrite the working binary.
            if (Test-ValidExe $out) {
                $got = (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash.ToLower()
                if ($got -ne $sums[$item.name]) {
                    # Retry rather than return: a corrupted transfer usually
                    # succeeds on the next attempt, and the working exe is
                    # untouched either way.
                    Write-Host "  CHECKSUM MISMATCH on $($item.name) (retry $i)" -ForegroundColor Red
                    Write-Host "    expected $($sums[$item.name])" -ForegroundColor DarkGray
                    Write-Host "    got      $got" -ForegroundColor DarkGray
                    Start-Sleep -Seconds (2 * $i); continue
                }
                Write-Host "  $($item.name) checksum OK" -ForegroundColor Green
                return $out
            }
            Write-Host "  downloaded $($item.name) failed validation (retry $i)..." -ForegroundColor Yellow
        } catch { Start-Sleep -Seconds (2 * $i) }
    }
    return $null
}

# Pause the auto-restart supervisors so they can't relaunch the OLD exe during
# the swap (which would re-lock the file or leave two instances). Re-enabled in
# the finally block no matter what happens.
# Disabling a task does not stop the instance already running since logon - the
# node's launcher, which restarts the node whenever it exits - so also hold its
# pause file (setup-digiasset.ps1 Test-SupervisorPaused); removed in the finally.
$pauseFile = Join-Path $DigiAssetDir 'supervisor.pause'
try { Set-Content -Path $pauseFile -Value "$(Get-Date -Format s) update-binaries: replacing binaries" -Encoding ASCII } catch {}
$disabledSupervisors = @()
foreach ($tn in $Supervisors) {
    try { if (Get-ScheduledTask -TaskName $tn -EA SilentlyContinue) { Disable-ScheduledTask -TaskName $tn -EA Stop | Out-Null; $disabledSupervisors += $tn } } catch {}
}

$updated = 0
$restartList = @()
try {
    foreach ($it in $items) {
        if (-not $it.want) { continue }
        $src = Get-SourceExe $it
        if (-not $src) { Write-Host "  skip $($it.name) - could not get it (not built / not in the release?)" -ForegroundColor Yellow; continue }
        $dst = Join-Path $DigiAssetDir $it.name
        if ($it.proc -and (Get-Process $it.proc -ErrorAction SilentlyContinue)) {
            # The node runs SQLite with journal_mode=MEMORY, so a hard kill mid-write can
            # tear chain.db. Ask it to shut down the way ctrl-c does (finish the block,
            # flush) and give it 2 min; kill only if it will not go. The pool server has
            # no such command and keeps the old behaviour.
            if ($it.proc -eq 'DigiAssetWindows') {
                Write-Host '  stopping the node cleanly (up to 2 min)...' -ForegroundColor Yellow
                $null = Invoke-NodeShutdownRpc
                for ($w = 0; $w -lt 120 -and (Get-Process $it.proc -ErrorAction SilentlyContinue); $w++) { Start-Sleep -Seconds 1 }
            }
            Get-Process $it.proc -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
            # Wait until every instance is really gone so the .exe unlocks before copy.
            for ($w = 0; $w -lt 20 -and (Get-Process $it.proc -ErrorAction SilentlyContinue); $w++) { Start-Sleep -Milliseconds 500 }
            if (Get-Process $it.proc -ErrorAction SilentlyContinue) { Write-Host "  WARNING: $($it.proc) still running after kill" -ForegroundColor Red }
            else { Write-Host "  stopped $($it.proc)" -ForegroundColor Yellow }
        }
        # Back up the working exe so a bad copy can be rolled back.
        $bak = "$dst.bak"
        if (Test-Path $dst) { try { Copy-Item -LiteralPath $dst -Destination $bak -Force } catch {} }
        # Copy, retrying briefly in case the file is momentarily still locked.
        $copied = $false
        for ($c = 1; $c -le 6 -and -not $copied; $c++) {
            try { Copy-Item -LiteralPath $src -Destination $dst -Force; $copied = $true }
            catch { Start-Sleep -Seconds 1 }
        }
        if (-not $copied) { Write-Host "  FAILED to update $($it.name) - file locked (is it still running?)" -ForegroundColor Red; continue }
        # Lock the exe in place, then check what is ACTUALLY there before anything
        # runs it: a real exe, and (from a release) the signed hash. Roll back if not.
        Lock-AdminFile $dst
        $bad = -not (Test-ValidExe $dst)
        if (-not $bad -and -not $FromBuild) { $bad = ((Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower() -ne (Get-ReleaseChecksums)[$it.name]) }
        if ($bad) {
            Write-Host "  update of $($it.name) did not produce the verified file - rolling back to the previous version." -ForegroundColor Red
            if (Test-Path $bak) { try { Copy-Item -LiteralPath $bak -Destination $dst -Force } catch {} }
            continue
        }
        $updated++
        Write-Host "  + updated $($it.name)" -ForegroundColor Green
        if ($it.restart) { $restartList += @{ exe = $dst; proc = $it.proc } }
    }

    # Refresh the web console before restarting the node so it finds web\ at boot.
    # UNCONDITIONAL, deliberately. This used to be gated on `$updated -gt 0`, so a
    # box whose exes were already current never refreshed its web\ folder - and a
    # release that changes only the console (new dashboard cards, new RPC doc
    # pages) shipped nothing at all. The symptom is nasty: the version badge reads
    # the new build, because it comes from the live status JSON, while the page
    # around it is the old one. Re-extracting a ~240 KB zip costs nothing next to
    # that, so it now happens on every run (the up-to-date path above does it too).
    Update-WebConsole

    if ($updated -gt 0) {
        foreach ($r in $restartList) {
            # Only start it if it isn't somehow already running (supervisors are paused).
            if (-not (Get-Process $r.proc -ErrorAction SilentlyContinue)) {
                Start-Process -FilePath $r.exe -WorkingDirectory $DigiAssetDir -WindowStyle Normal
                Write-Host "  restarted $(Split-Path -Leaf $r.exe)" -ForegroundColor Green
            }
        }
        if (-not $FromBuild -and $tag) { Set-InstalledTag $tag }
    }
}
finally {
    # Always restore the supervisors so the node keeps auto-starting normally.
    foreach ($tn in $disabledSupervisors) { try { Enable-ScheduledTask -TaskName $tn -EA Stop | Out-Null } catch {} }
    Remove-Item $pauseFile -Force -ErrorAction SilentlyContinue
    try { Remove-TreeSafe $Tmp } catch {}
}

if ($updated -eq 0) { Write-Host "`nNothing updated." -ForegroundColor Yellow; return }
Write-Host "`nDone. Updated $updated binary(ies) in $DigiAssetDir." -ForegroundColor Green
if ($restartList.Count -eq 0) { Write-Host "(Apps weren't running - they'll start via your logon tasks / next login.)" -ForegroundColor Gray }
