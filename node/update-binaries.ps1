<#
.SYNOPSIS
    Update the DigiAsset binaries to the latest GitHub release in ONE step:
    download the newest DigiAssetWindows.exe (+ cli, + optionally the pool server)
    from the repo's Releases, stop the running app, copy the new exe in, restart.

.DESCRIPTION
    Pulls from https://github.com/chopperbriano/DigiAssetWindows/releases/latest by
    default. The node's built-in maintenance task already auto-updates on a schedule;
    this is for updating on demand (and for the pool exe, which isn't auto-updated).

.PARAMETER DigiAssetDir  Where the exes live (default C:\DigiAssetWindows).
.PARAMETER IncludePool   Also update DigiAssetPoolServer.exe (auto-on if it's already there).
.PARAMETER FromBuild     Use locally-built exes in .\build instead of GitHub.
.PARAMETER Build         With -FromBuild, run the cmake Release build first.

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
    [string]$Tag = '',              # install this release (e.g. a pre-release canary) instead of the latest
    [string]$Config = 'Release',
    [switch]$NoSelfUpdate           # internal: set on the run started by the self-update, so it can't loop
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ScriptVersion = '2.9.0'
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
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $RepoRoot 'build'
$Tmp      = Join-Path $env:TEMP 'digiasset-update'

# Elevate: writing into C:\DigiAssetWindows and stopping processes may need admin.
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        $a = "-ExecutionPolicy Bypass -File `"$PSCommandPath`" -DigiAssetDir `"$DigiAssetDir`" -Config `"$Config`""
        if ($IncludePool) { $a += ' -IncludePool' }
        if ($FromBuild)   { $a += ' -FromBuild' }
        if ($Build)       { $a += ' -Build' }
        if ($Force)       { $a += ' -Force' }
        if ($Tag)         { $a += " -Tag `"$Tag`"" }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $a
        return
    } else { throw 'Run this in an elevated (Administrator) PowerShell.' }
}

Write-Host "=== Update DigiAsset binaries  (v$ScriptVersion) ===" -ForegroundColor Cyan
if (-not (Test-Path $DigiAssetDir)) { New-Item -ItemType Directory -Force -Path $DigiAssetDir | Out-Null }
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

if ($FromBuild) {
    Write-Host "Source: local build ($BuildDir, $Config)" -ForegroundColor Gray
} else {
    $tag = $Tag
    if (-not $tag) {
        try { $tag = (Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'digiasset-updater' } -TimeoutSec 20).tag_name } catch {}
    }
    Write-Host "Source: GitHub release $(if ($tag) { $tag } else { 'latest' })" -ForegroundColor Gray
}
Write-Host "Target: $DigiAssetDir`n" -ForegroundColor Gray

# Already-up-to-date fast path: skip the download + node restart if this exact
# release is already installed - recorded in .installed-tag by this script and
# update-node.ps1, or in state\versions.json by the maintenance task (setup).
# -Force overrides. The web console is still refreshed (below).
$tagFile   = Join-Path $DigiAssetDir '.installed-tag'
$stateFile = Join-Path $DigiAssetDir 'state\versions.json'
function Get-InstalledTags {
    $t = @()
    try { $t += ((Get-Content $tagFile -Raw -ErrorAction Stop) + '').Trim() } catch {}
    try { $t += "$((Get-Content $stateFile -Raw -ErrorAction Stop | ConvertFrom-Json).digiasset)".Trim() } catch {}
    return @($t | Where-Object { $_ })
}
# Record the release in both places, so the maintenance task doesn't install it again.
function Set-InstalledTags([string]$t) {
    try { Set-Content -Path $tagFile -Value $t -Encoding ASCII } catch {}
    try {
        if (Test-Path $stateFile) {
            $j = Get-Content $stateFile -Raw | ConvertFrom-Json
            if ($j.PSObject.Properties.Name -contains 'digiasset') { $j.digiasset = $t } else { $j | Add-Member -NotePropertyName digiasset -NotePropertyValue $t }
            ($j | ConvertTo-Json) | Set-Content -Path $stateFile -Encoding UTF8
        }
    } catch {}
}
$upToDate = (-not $FromBuild -and -not $Force -and $tag -and ((Get-InstalledTags) -contains $tag))

# node + cli always; pool if asked or already present (so node boxes don't get it).
$wantPool = $IncludePool -or (Test-Path (Join-Path $DigiAssetDir 'DigiAssetPoolServer.exe'))
$items = @(
    @{ name = 'DigiAssetWindows.exe';     buildSub = 'src';  proc = 'DigiAssetWindows';    restart = $true;  want = $true     },
    @{ name = 'DigiAssetWindows-cli.exe'; buildSub = 'cli';  proc = $null;                 restart = $false; want = $true     },
    @{ name = 'DigiAssetPoolServer.exe';  buildSub = 'pool'; proc = 'DigiAssetPoolServer'; restart = $true;  want = $wantPool }
)

# The release's SHA256SUMS, fetched once for the whole run from the tag read
# above (not releases/latest, so sums and files are one release), and only
# accepted if SHA256SUMS.sig verifies against $ReleasePublicKey. Anything that
# fails - missing sums, missing or bad signature - stops the update: an
# unverified exe never replaces a working one.
$script:ReleaseSums = $null
$script:ReleaseBase = if ($tag) { "https://github.com/$Repo/releases/download/$tag" } else { "https://github.com/$Repo/releases/latest/download" }
function Get-ReleaseChecksums {
    if ($script:ReleaseSums) { return $script:ReleaseSums }
    $out = Join-Path $Tmp 'SHA256SUMS'
    $sig = "$out.sig"
    try {
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS" -OutFile $out -UseBasicParsing -TimeoutSec 60
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS.sig" -OutFile $sig -UseBasicParsing -TimeoutSec 60
    } catch { throw "this release has no signed SHA256SUMS ($($_.Exception.Message)) - not updating" }
    $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
    $rsa.PersistKeyInCsp = $false
    $rsa.FromXmlString($ReleasePublicKey)
    $ok = $false
    try { $ok = $rsa.VerifyData([IO.File]::ReadAllBytes($out), 'SHA256', [Convert]::FromBase64String(([IO.File]::ReadAllText($sig)).Trim())) } catch {}
    if (-not $ok) { throw 'the release signature does NOT verify against the release key - it may have been tampered with. Not updating.' }
    Write-Host '  release signature verified' -ForegroundColor Green
    $map = @{}
    foreach ($line in (Get-Content -LiteralPath $out -ErrorAction SilentlyContinue)) {
        if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(\S.*?)\s*$') { $map[$Matches[2]] = $Matches[1].ToLower() }
    }
    if ($map.Count -eq 0) { throw 'the signed SHA256SUMS is empty - not updating' }
    $script:ReleaseSums = $map
    return $map
}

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

# Refresh the :8090 web console (the web\ folder next to the exe). From a local
# build we copy the repo's web\; from a release we download web.zip. Must run
# BEFORE the node restarts, since the server picks its web root at startup.
function Update-WebConsole {
    $dest = Join-Path $DigiAssetDir 'web'
    try {
        if ($FromBuild) {
            $srcWeb = Join-Path $RepoRoot 'web'
            if (-not (Test-Path (Join-Path $srcWeb 'index.html'))) { return }
            if (Test-Path $dest) { Remove-Item $dest -Recurse -Force -ErrorAction SilentlyContinue }
            Copy-Item -LiteralPath $srcWeb -Destination $DigiAssetDir -Recurse -Force
            Write-Host "  + web console (from build)" -ForegroundColor Green
        } else {
            $zip = Join-Path $Tmp 'web.zip'
            $sums = Get-ReleaseChecksums
            if (-not $sums.ContainsKey('web.zip')) { Write-Host "  (web.zip not in this release - keeping existing web console)" -ForegroundColor DarkGray; return }
            try { Invoke-WebRequest "$script:ReleaseBase/web.zip" -OutFile $zip -UseBasicParsing -TimeoutSec 120 }
            catch { Write-Host "  (web.zip download failed - keeping existing web console)" -ForegroundColor DarkGray; return }
            if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLower() -ne $sums['web.zip']) {
                Write-Host "  (web.zip failed its signed checksum - keeping existing web console)" -ForegroundColor Yellow; return
            }
            if (Test-Path $dest) { Remove-Item $dest -Recurse -Force -ErrorAction SilentlyContinue }
            Expand-Archive -Path $zip -DestinationPath $DigiAssetDir -Force   # zip has a top-level web\ folder
            Write-Host "  + web console (from release)" -ForegroundColor Green
        }
    } catch { Write-Host "  (web console refresh skipped: $($_.Exception.Message))" -ForegroundColor Yellow }
}

# The setup script and node tools from the same signed release, so the maintenance
# task runs code that matches these binaries. Never replaces a script with an
# older version: on a box moved ahead to a pre-release, the maintenance task (which
# follows releases/latest) must not undo it.
function Get-ScriptVersionOf([string]$path) {
    try {
        foreach ($line in [IO.File]::ReadLines($path)) {
            $m = [regex]::Match($line, '^\$(?:SCRIPT_VERSION|ScriptVersion)\s*=\s*''(\d+(?:\.\d+){1,3})''')
            if ($m.Success) { return [version]$m.Groups[1].Value }
        }
    } catch {}
    return $null
}
function Update-ReleaseScripts {
    if ($FromBuild) { return }
    $sums = Get-ReleaseChecksums
    foreach ($name in 'setup-digiasset.ps1','monitor-node.ps1','stop-node.ps1','update-node.ps1','memwatch.ps1') {
        try {
            if (-not $sums.ContainsKey($name)) { continue }
            $dest = Join-Path $DigiAssetDir $name
            if ((Test-Path $dest) -and (Get-FileHash -LiteralPath $dest -Algorithm SHA256).Hash.ToLower() -eq $sums[$name]) { continue }
            $out = Join-Path $Tmp $name
            Invoke-WebRequest -Uri "$script:ReleaseBase/$name" -OutFile $out -UseBasicParsing -TimeoutSec 120
            if ((Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash.ToLower() -ne $sums[$name]) { Write-Host "  ($name failed its signed checksum - kept the current copy)" -ForegroundColor Yellow; continue }
            $perr = $null
            $null = [System.Management.Automation.Language.Parser]::ParseFile($out, [ref]$null, [ref]$perr)
            if ($perr -and $perr.Count -gt 0) { Write-Host "  ($name did not parse - kept the current copy)" -ForegroundColor Yellow; continue }
            $n = Get-ScriptVersionOf $out; $c = if (Test-Path $dest) { Get-ScriptVersionOf $dest } else { $null }
            if ($n -and $c -and $n -lt $c) { continue }
            Copy-Item -LiteralPath $out -Destination $dest -Force
            Write-Host "  + $name" -ForegroundColor Green
        } catch { Write-Host "  ($name refresh skipped: $($_.Exception.Message))" -ForegroundColor Yellow }
    }
}

# Update this script itself first, from the same signed release, and hand the run
# over to the new copy - so `-Tag <pre-release>` runs the updater that ships with
# it. Only the installed copy in $DigiAssetDir does this (a copy run from %TEMP% was
# just downloaded anyway), never to an older version, and the new copy is started
# with -NoSelfUpdate so it can't loop.
if (-not $FromBuild -and -not $NoSelfUpdate -and $PSCommandPath -and
    ($PSCommandPath -ieq (Join-Path $DigiAssetDir 'update-binaries.ps1'))) {
    try {
        $sums = Get-ReleaseChecksums
        $me = 'update-binaries.ps1'
        if ($sums.ContainsKey($me) -and (Get-FileHash -LiteralPath $PSCommandPath -Algorithm SHA256).Hash.ToLower() -ne $sums[$me]) {
            $out = Join-Path $Tmp $me
            Invoke-WebRequest -Uri "$script:ReleaseBase/$me" -OutFile $out -UseBasicParsing -TimeoutSec 120
            $perr = $null
            $null = [System.Management.Automation.Language.Parser]::ParseFile($out, [ref]$null, [ref]$perr)
            $n = Get-ScriptVersionOf $out
            if ((Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash.ToLower() -ne $sums[$me]) {
                Write-Host "  (the release's $me failed its signed checksum - carrying on with this copy)" -ForegroundColor Yellow
            } elseif ($perr -and $perr.Count -gt 0) {
                Write-Host "  (the release's $me did not parse - carrying on with this copy)" -ForegroundColor Yellow
            } elseif ($n -and $n -gt [version]$ScriptVersion) {
                Copy-Item -LiteralPath $out -Destination $PSCommandPath -Force
                Write-Host "  + $me updated itself to v$n - continuing with the new copy" -ForegroundColor Green
                $relaunch = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath, '-NoSelfUpdate',
                              '-DigiAssetDir', $DigiAssetDir, '-Config', $Config)
                if ($tag)         { $relaunch += @('-Tag', $tag) }
                if ($IncludePool) { $relaunch += '-IncludePool' }
                if ($Force)       { $relaunch += '-Force' }
                & powershell.exe @relaunch
                exit $LASTEXITCODE
            }
        }
    } catch { Write-Host "  (self-update skipped: $($_.Exception.Message))" -ForegroundColor Yellow }
}

if ($upToDate) {
    Write-Host "Already on release $tag - binaries not touched." -ForegroundColor Green
    Write-Host "(Use -Force to reinstall it anyway.)" -ForegroundColor Gray
    # A release can change only the web console or the scripts, so refresh those anyway.
    Update-WebConsole
    Update-ReleaseScripts
    return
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
                $cli = Join-Path $DigiAssetDir 'DigiAssetWindows-cli.exe'
                if (Test-Path $cli) {
                    Write-Host '  stopping the node cleanly (up to 2 min)...' -ForegroundColor Yellow
                    try { Push-Location $DigiAssetDir; & $cli shutdown 2>$null | Out-Null } catch {} finally { Pop-Location }
                    for ($w = 0; $w -lt 120 -and (Get-Process $it.proc -ErrorAction SilentlyContinue); $w++) { Start-Sleep -Seconds 1 }
                }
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
        # Validate what we just wrote; roll back from .bak if it's not a real exe.
        if (-not (Test-ValidExe $dst)) {
            Write-Host "  update of $($it.name) produced an INVALID file - rolling back to the previous version." -ForegroundColor Red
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
    # that, so it now happens on every run.
    Update-WebConsole
    Update-ReleaseScripts

    if ($updated -gt 0) {
        foreach ($r in $restartList) {
            # Only start it if it isn't somehow already running (supervisors are paused).
            if (-not (Get-Process $r.proc -ErrorAction SilentlyContinue)) {
                Start-Process -FilePath $r.exe -WorkingDirectory $DigiAssetDir -WindowStyle Normal
                Write-Host "  restarted $(Split-Path -Leaf $r.exe)" -ForegroundColor Green
            }
        }
        if (-not $FromBuild -and $tag) { Set-InstalledTags $tag }
    }
}
finally {
    # Always restore the supervisors so the node keeps auto-starting normally.
    foreach ($tn in $disabledSupervisors) { try { Enable-ScheduledTask -TaskName $tn -EA Stop | Out-Null } catch {} }
    Remove-Item $pauseFile -Force -ErrorAction SilentlyContinue
}

if ($updated -eq 0) { Write-Host "`nNothing updated." -ForegroundColor Yellow; return }
Write-Host "`nDone. Updated $updated binary(ies) in $DigiAssetDir." -ForegroundColor Green
if ($restartList.Count -eq 0) { Write-Host "(Apps weren't running - they'll start via your logon tasks / next login.)" -ForegroundColor Gray }
