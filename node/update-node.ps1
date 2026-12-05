<#
.SYNOPSIS
    Simple NODE-only binary updater. Pulls the latest DigiAssetWindows.exe (+ the
    matching cli) from the GitHub release and swaps them in. No pool, no build.

.DESCRIPTION
    For a plain node box. Downloads the two node exes from the latest release,
    verifies each is a real Windows binary, stops the node CLEANLY (so chain.db
    is not torn), swaps the files, and restarts. The auto-restart scheduled tasks
    are paused during the swap so they cannot relaunch the old exe mid-copy.

    Does nothing if already on the latest release (unless -Force).

.PARAMETER DigiAssetDir  Node folder (default C:\DigiAssetWindows).
.PARAMETER Force         Reinstall even if already on the latest release.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\update-node.ps1
.EXAMPLE
    # one-liner to fetch + run the latest copy of this script itself:
    iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/update-node.ps1 -OutFile "$env:TEMP\update-node.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-node.ps1"
#>
[CmdletBinding()]
param(
    [string]$DigiAssetDir = 'C:\DigiAssetWindows',
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo        = 'chopperbriano/DigiAssetWindows'
$Supervisors = @('DigiStampNode', 'DigiStampMaintenance')   # auto-restart tasks to pause during the swap
$Files       = @('DigiAssetWindows.exe', 'DigiAssetWindows-cli.exe')
# Release signing key, public half (tools\release-key.ps1). Nothing from a
# release is installed unless its SHA256SUMS.sig verifies against it.
$ReleasePublicKey = '<RSAKeyValue><Modulus>s/xQsmSkcWTLaVt7oz71hZYUeNQNEGw83gMh502QSS9ULT8wU7sNTfj32Bb4KaWZTrjg2Mz4lTUbexeV/3/A7OX/MRRrSHbOksP0uvdMgfMZUveTG+pFc9PTOvMEvT4OUOYX+Et4GDlYhoZL6Xo/bI4I9fb8Hssi/AIE/ifzmzq1Wjob/+Q/8/940ehZo5MYY35Q9MNiHyTogprjlVo2uMIYH8h3ZJFLXpJArM58NRGxTwS/HeAA62nQGxeXd+Z+3pyJeZDZy08IrrOcJxrIKgFY+/vdeJF4DtZg+roEz2k8jxBQG9IuN25lQN68rz66qmzIlfhCeO1DodVprgFQKg5VoZ7O6JnzjHb1Zz/z7w+3uh/JltSBUoWL10rLAigT92Wyg5U/7ZYQzoaypWkIm65au4MeDhj0bl3TfLIuX+vb3Q5VQ82WJHkc416BpjzpqSxm1EmGaDj6NyAm9hmY83xs+poRtBP6TgF9XreDXPfTWiD9xsYbyWJgC6Qsm4+F</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>'

function Say($m, $c = 'Gray') { Write-Host $m -ForegroundColor $c }

# Refresh the local web console (dashboard + RPC reference served on :8090).
# The static files live in a web\ folder next to the exe and ship as web.zip in
# the release. Non-fatal: a release without web.zip just leaves the existing
# web\ in place, and the swapped exe still runs fine.
function Update-WebAssets($dir, $repo) {
    try { $sums = Get-SignedSums } catch { Say "  (web console not updated: $($_.Exception.Message))" 'Yellow'; return }
    if (-not $sums.ContainsKey('web.zip')) { Say '  (web.zip not in this release - keeping existing web console)' 'DarkGray'; return }
    $zip = Join-Path $env:TEMP 'dgb-web.zip'
    try { Invoke-WebRequest -Uri "$script:ReleaseBase/web.zip" -OutFile $zip -UseBasicParsing -TimeoutSec 120 }
    catch { Say '  (web.zip download failed - keeping existing web console)' 'DarkGray'; return }
    if ((Get-FileHash $zip -Algorithm SHA256).Hash.ToLower() -ne $sums['web.zip']) {
        Say '  (web.zip failed its signed checksum - keeping existing web console)' 'Yellow'; return
    }
    try {
        $dest = Join-Path $dir 'web'
        if (Test-Path $dest) { Remove-Item $dest -Recurse -Force -ErrorAction SilentlyContinue }
        Expand-Archive -Path $zip -DestinationPath $dir -Force   # zip has a top-level web\ folder
        Say '  updated web console (dashboard + RPC reference)' 'Green'
    } catch { Say "  (could not extract web.zip: $($_.Exception.Message))" 'Yellow' }
    finally { Remove-Item $zip -Force -ErrorAction SilentlyContinue }
}

# The release's SHA256SUMS as a name -> hash map, accepted only if SHA256SUMS.sig
# verifies against $ReleasePublicKey. Throws otherwise. Fetched once per run, from
# the tag read below (not releases/latest), so sums and files are one release.
$script:SignedSums = $null
$script:ReleaseBase = "https://github.com/$Repo/releases/latest/download"
function Get-SignedSums {
    if ($script:SignedSums) { return $script:SignedSums }
    $sf = Join-Path $env:TEMP 'dgb-SHA256SUMS'
    try {
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS" -OutFile $sf -UseBasicParsing -TimeoutSec 60
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS.sig" -OutFile "$sf.sig" -UseBasicParsing -TimeoutSec 60
    } catch { throw "this release has no signed SHA256SUMS ($($_.Exception.Message))" }
    $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
    $rsa.PersistKeyInCsp = $false
    $rsa.FromXmlString($ReleasePublicKey)
    $ok = $false
    try { $ok = $rsa.VerifyData([IO.File]::ReadAllBytes($sf), 'SHA256', [Convert]::FromBase64String(([IO.File]::ReadAllText("$sf.sig")).Trim())) } catch {}
    if (-not $ok) { throw 'the release signature does NOT verify against the release key - it may have been tampered with' }
    $map = @{}
    foreach ($line in (Get-Content $sf)) {
        if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(\S.*?)\s*$') { $map[$Matches[2]] = $Matches[1].ToLower() }
    }
    if ($map.Count -eq 0) { throw 'the signed SHA256SUMS is empty' }
    $script:SignedSums = $map
    return $map
}

# A real Windows .exe starts with 'MZ' and is not tiny - reject a truncated
# download or an HTML/error page before it overwrites the working binary.
function Test-Exe($p) {
    if (-not (Test-Path $p) -or (Get-Item $p).Length -lt 100KB) { return $false }
    $b = [byte[]](Get-Content -Path $p -Encoding Byte -TotalCount 2)
    return ($b.Length -eq 2 -and $b[0] -eq 0x4D -and $b[1] -eq 0x5A)
}

# Elevation: stopping the process + writing into C:\DigiAssetWindows needs admin.
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        $a = "-ExecutionPolicy Bypass -File `"$PSCommandPath`" -DigiAssetDir `"$DigiAssetDir`""
        if ($Force) { $a += ' -Force' }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $a
        return
    }
    throw 'Run this in an elevated (Administrator) PowerShell.'
}

$ScriptVersion = '1.4.0'
Say "=== Update DigiAsset node binaries  (v$ScriptVersion) ===" 'Cyan'
if (-not (Test-Path $DigiAssetDir)) { throw "Node folder not found: $DigiAssetDir (pass -DigiAssetDir)." }

# What is the latest release?
$tag = ''
try { $tag = (Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'node-updater' } -TimeoutSec 20).tag_name } catch {}
Say ("Latest release: " + $(if ($tag) { $tag } else { '(could not read - will still try)' })) 'White'
if ($tag) { $script:ReleaseBase = "https://github.com/$Repo/releases/download/$tag" }

# Already up to date?
# Still refresh the web console before returning. The exes and the :8090 console
# ship in the same release but are separate files, and a box can legitimately have
# current exes with a stale web\ folder - a partly-failed earlier run, a manual exe
# copy, or simply that this check passed on a release whose only change WAS the
# console. Skipping it produces a confusing result: the version badge reads the new
# build (it comes from the live status JSON) while the page around it is the old
# one. Re-extracting a ~240 KB zip is cheap enough to just always do.
# Installed release: .installed-tag (this script, update-binaries.ps1) or
# state\versions.json (the maintenance task). Either one counts, and both are
# written after an update, so neither side installs the same release twice.
$tagFile   = Join-Path $DigiAssetDir '.installed-tag'
$stateFile = Join-Path $DigiAssetDir 'state\versions.json'
function Get-InstalledTags {
    $t = @()
    try { $t += ((Get-Content $tagFile -Raw -ErrorAction Stop) + '').Trim() } catch {}
    try { $t += "$((Get-Content $stateFile -Raw -ErrorAction Stop | ConvertFrom-Json).digiasset)".Trim() } catch {}
    return @($t | Where-Object { $_ })
}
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
if (-not $Force -and $tag -and ((Get-InstalledTags) -contains $tag)) {
    Say "Already on $tag - checking the web console is current..." 'Green'
    Update-WebAssets $DigiAssetDir $Repo
    Say "Nothing else to do. (Use -Force to reinstall the binaries.)" 'Green'
    return
}

# Download + validate both exes BEFORE touching anything installed.
$tmp = Join-Path $env:TEMP 'dgb-node-update'
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
$downloaded = @{}
foreach ($f in $Files) {
    $url = "$script:ReleaseBase/$f"
    $out = Join-Path $tmp $f
    Say "Downloading $f..."
    $ok = $false
    for ($i = 1; $i -le 3 -and -not $ok; $i++) {
        try { Invoke-WebRequest -Uri $url -OutFile $out -UseBasicParsing -TimeoutSec 180; $ok = (Test-Exe $out) }
        catch { Start-Sleep -Seconds (2 * $i) }
    }
    if (-not $ok) { throw "Could not download a valid $f from the latest release." }
    $downloaded[$f] = $out
}

# Check each download against the release's SIGNED SHA256SUMS before anything
# installed is touched. No signature, a bad signature, a missing entry or a
# mismatch all stop here with the installed binaries untouched.
$sums = Get-SignedSums
foreach ($f in $Files) {
    if (-not $sums.ContainsKey($f)) { throw "the signed SHA256SUMS has no entry for $f - not installing it." }
    $got = (Get-FileHash $downloaded[$f] -Algorithm SHA256).Hash.ToLower()
    if ($sums[$f] -ne $got) { throw "$f failed its signed SHA256 check - not installing it. The installed binaries are untouched." }
}
Say '  release signature and checksums verified' 'Green'

# Pause the auto-restart tasks so they can't relaunch the old exe during the swap.
# Disabling a task does not stop the copy of it already running since logon - the
# node's launcher, which restarts the node whenever it exits - so also hold its
# pause file (setup-digiasset.ps1 Test-SupervisorPaused) until the swap is done.
$pauseFile = Join-Path $DigiAssetDir 'supervisor.pause'
try { Set-Content -Path $pauseFile -Value "$(Get-Date -Format s) update-node: replacing the node binaries" -Encoding ASCII } catch {}
$disabled = @()
foreach ($t in $Supervisors) {
    try { if (Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue) { Disable-ScheduledTask -TaskName $t -ErrorAction Stop | Out-Null; $disabled += $t } } catch {}
}

try {
    # Stop the node CLEANLY first (a force-kill can tear chain.db); force only if it
    # won't exit. It finishes its current block and flushes chain.db, so give it time.
    $cli = Join-Path $DigiAssetDir 'DigiAssetWindows-cli.exe'
    if (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue) {
        Say "Stopping the node (clean shutdown, up to 2 min)..."
        if (Test-Path $cli) { try { Push-Location $DigiAssetDir; & $cli shutdown 2>$null | Out-Null } catch {} finally { Pop-Location } }
        for ($i = 0; $i -lt 120 -and (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Seconds 1 }
        if (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue) {
            Say '  node did not exit within 2 min - forcing it.' 'Yellow'
            Get-Process DigiAssetWindows -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        }
        Start-Sleep -Seconds 2
    }

    foreach ($f in $Files) {
        Copy-Item -Path $downloaded[$f] -Destination (Join-Path $DigiAssetDir $f) -Force
        Say "  updated $f" 'Green'
    }
    Update-WebAssets $DigiAssetDir $Repo
    if ($tag) { Set-InstalledTags $tag }
} finally {
    foreach ($t in $disabled) { try { Enable-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue | Out-Null } catch {} }
    Remove-Item $pauseFile -Force -ErrorAction SilentlyContinue
}

# Restart the node now (the re-enabled tasks also keep it up on future boots/logons).
$node = Join-Path $DigiAssetDir 'DigiAssetWindows.exe'
if (Test-Path $node) {
    Say "Restarting the node..."
    Start-Process -FilePath $node -WorkingDirectory $DigiAssetDir -WindowStyle Normal
}
Say ("Done - node updated" + $(if ($tag) { " to $tag" } else { '' }) + ".") 'Green'
