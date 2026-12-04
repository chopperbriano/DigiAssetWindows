<#
.SYNOPSIS
    Simple NODE-only binary updater. Pulls the latest DigiAssetWindows.exe (+ the
    matching cli) from the GitHub release and swaps them in. No pool, no build.

.DESCRIPTION
    For a plain node box. Downloads the two node exes from the latest release,
    verifies each is a real Windows binary, stops the node CLEANLY (so chain.db
    is not torn), swaps the files, and restarts. The auto-restart scheduled tasks
    are paused during the swap so they cannot relaunch the old exe mid-copy.

    Only a release whose SHA256SUMS.sig verifies against the release key is used,
    whose signed SHA256SUMS names that same release ("# release <tag>"), and that
    is not older than the release installed here (rollback protection).

    Does nothing if already on the latest release (unless -Force).

.PARAMETER DigiAssetDir  Node folder (default C:\DigiAssetWindows).
.PARAMETER Force         Reinstall even if already on the latest release (never an OLDER one).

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
# A signed SHA256SUMS without a "# release <tag>" line is only accepted for a
# release up to this one (the last published before the line existed) - see setup.
$LastUntaggedRelease = 'v0.3.3-win.155'

function Say($m, $c = 'Gray') { Write-Host $m -ForegroundColor $c }

# --- Shared with setup-digiasset.ps1 / update-binaries.ps1 (keep in step) -----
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
$StateFile = Join-Path $DigiAssetDir 'state\versions.json'
$tagFile   = Join-Path $DigiAssetDir '.installed-tag'
# Installed release: the newer of setup's state\versions.json 'digiasset' and .installed-tag.
function Get-InstalledTag {
    $a = ''; $b = ''
    try { if (Test-Path -LiteralPath $StateFile) { $a = "$((Get-Content -LiteralPath $StateFile -Raw | ConvertFrom-Json).digiasset)" } } catch {}
    try { if (Test-Path -LiteralPath $tagFile) { $b = "$(Get-Content -LiteralPath $tagFile -Raw)".Trim() } } catch {}
    return (Get-NewerTag $a $b)
}
# Record it in both, so setup's maintenance task sees this update too.
function Set-InstalledTag([string]$tag) {
    try {
        if (Test-Path -LiteralPath $tagFile) { Remove-Item -LiteralPath $tagFile -Force }
        [IO.File]::WriteAllText($tagFile, "$tag`r`n", (New-Object Text.ASCIIEncoding))
        Lock-AdminFile $tagFile
    } catch { Say "  (could not write ${tagFile}: $($_.Exception.Message))" 'Yellow' }
    try {
        if (Test-Path -LiteralPath $StateFile) {
            $j = Get-Content -LiteralPath $StateFile -Raw | ConvertFrom-Json
            $j | Add-Member -NotePropertyName digiasset -NotePropertyValue $tag -Force
            ($j | ConvertTo-Json) | Set-Content -LiteralPath $StateFile -Encoding UTF8
        }
    } catch { Say "  (could not update ${StateFile}: $($_.Exception.Message))" 'Yellow' }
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

# Refresh the local web console (dashboard + RPC reference served on :8090).
# The static files live in a web\ folder next to the exe and ship as web.zip in
# the release. Non-fatal: a release without web.zip just leaves the existing
# web\ in place, and the swapped exe still runs fine. Unpacked in $tmp and copied
# in; the old web\ is removed without following links.
function Update-WebAssets($dir, $repo) {
    try { $sums = Get-SignedSums } catch { Say "  (web console not updated: $($_.Exception.Message))" 'Yellow'; return }
    if (-not $sums.ContainsKey('web.zip')) { Say '  (web.zip not in this release - keeping existing web console)' 'DarkGray'; return }
    $zip = Join-Path $tmp 'dgb-web.zip'
    try { Invoke-WebRequest -Uri "$script:ReleaseBase/web.zip" -OutFile $zip -UseBasicParsing -TimeoutSec 120 }
    catch { Say '  (web.zip download failed - keeping existing web console)' 'DarkGray'; return }
    if ((Get-FileHash $zip -Algorithm SHA256).Hash.ToLower() -ne $sums['web.zip']) {
        Say '  (web.zip failed its signed checksum - keeping existing web console)' 'Yellow'; return
    }
    $stage = Join-Path $tmp 'web-stage'
    try {
        Remove-TreeSafe $stage
        Expand-Archive -Path $zip -DestinationPath $stage -Force   # zip has a top-level web\ folder
        $src = Join-Path $stage 'web'
        if (-not (Test-Path (Join-Path $src 'index.html'))) { throw 'web.zip has no web\index.html' }
        $dest = Join-Path $dir 'web'
        if (Test-Path -LiteralPath $dest) {
            $d = Get-Item -LiteralPath $dest -Force
            if ($d.Attributes -band [IO.FileAttributes]::ReparsePoint) { Remove-TreeSafe $dest }
            else { foreach ($c in @(Get-ChildItem -LiteralPath $dest -Force)) { Remove-TreeSafe $c.FullName } }   # keeps web\'s own (admin-only) ACL
        }
        if (-not (Test-Path -LiteralPath $dest)) { New-Item -ItemType Directory -Path $dest | Out-Null }
        Copy-Item -Path (Join-Path $src '*') -Destination $dest -Recurse -Force
        Say '  updated web console (dashboard + RPC reference)' 'Green'
    } catch { Say "  (could not update the web console: $($_.Exception.Message))" 'Yellow' }
    finally { Remove-Item $zip -Force -ErrorAction SilentlyContinue; try { Remove-TreeSafe $stage } catch {} }
}

# The release's SHA256SUMS as a name -> hash map, accepted only if SHA256SUMS.sig
# verifies against $ReleasePublicKey and its "# release" line names this release.
# Throws otherwise. Fetched once per run, from the tag read below (not
# releases/latest), so sums and files are one release.
$script:SignedSums = $null
$script:ReleaseBase = ''
function Get-SignedSums {
    if ($script:SignedSums) { return $script:SignedSums }
    $sf = Join-Path $tmp 'SHA256SUMS'
    try {
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS" -OutFile $sf -UseBasicParsing -TimeoutSec 60
        Invoke-WebRequest -Uri "$script:ReleaseBase/SHA256SUMS.sig" -OutFile "$sf.sig" -UseBasicParsing -TimeoutSec 60
    } catch { throw "this release has no signed SHA256SUMS ($($_.Exception.Message))" }
    $p = Test-SignedSums ([IO.File]::ReadAllBytes($sf)) ([IO.File]::ReadAllText("$sf.sig")) $tag
    if ($p.Error) { throw $p.Error }
    $script:SignedSums = $p.Hashes
    return $p.Hashes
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

$ScriptVersion = '1.3.0'
Say "=== Update DigiAsset node binaries  (v$ScriptVersion) ===" 'Cyan'
if (-not (Test-Path $DigiAssetDir)) { throw "Node folder not found: $DigiAssetDir (pass -DigiAssetDir)." }

# Downloads: setup's admin-only folder when it exists (setup 2.46+), else this
# administrator's own %TEMP%. Either way each exe is checked again once it is in
# place, before the node is started.
$sysDir = Join-Path $DigiAssetDir 'maintenance'
$tmp = if ((Test-Path -LiteralPath $sysDir) -and (Test-PathAdminOnly $sysDir)) { Join-Path $sysDir 'tmp\update-node' } else { Join-Path $env:TEMP 'dgb-node-update' }
Remove-TreeSafe $tmp
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

# What is the latest release? Its tag is what the signed SHA256SUMS is checked
# against, so no tag, no update.
$tag = ''
try { $tag = "$((Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'node-updater' } -TimeoutSec 20).tag_name)".Trim() } catch {}
if (-not (ConvertTo-ReleaseTag $tag)) { throw "Could not read the latest release tag from GitHub ('$tag') - try again later." }
$script:ReleaseBase = "https://github.com/$Repo/releases/download/$tag"
$installed = Get-InstalledTag
Say ("Latest release: $tag   installed: " + $(if ($installed) { $installed } else { '(unknown)' })) 'White'

# Never go back to an older release (rollback protection), even with -Force.
$cmp = Compare-ReleaseTag $tag $installed
if ($cmp -eq -1) { Say "NOT UPDATING: the latest release $tag is OLDER than the installed $installed." 'Red'; return }

# Already up to date?
# Still refresh the web console before returning. The exes and the :8090 console
# ship in the same release but are separate files, and a box can legitimately have
# current exes with a stale web\ folder - a partly-failed earlier run, a manual exe
# copy, or simply that this check passed on a release whose only change WAS the
# console. Skipping it produces a confusing result: the version badge reads the new
# build (it comes from the live status JSON) while the page around it is the old
# one. Re-extracting a ~240 KB zip is cheap enough to just always do.
if (-not $Force -and $cmp -eq 0) {
    Say "Already on $tag - checking the web console is current..." 'Green'
    Update-WebAssets $DigiAssetDir $Repo
    Set-InstalledTag $tag   # both markers agree from now on
    Remove-TreeSafe $tmp
    Say "Nothing else to do. (Use -Force to reinstall the binaries.)" 'Green'
    return
}

# Download + validate both exes BEFORE touching anything installed.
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

$installedOk = $false
try {
    # Stop the node CLEANLY first (a force-kill can tear chain.db); force only if it
    # won't exit. It finishes its current block and flushes chain.db, so give it time.
    if (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue) {
        Say "Stopping the node (clean shutdown, up to 2 min)..."
        $null = Invoke-NodeShutdownRpc
        for ($i = 0; $i -lt 120 -and (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Seconds 1 }
        if (Get-Process DigiAssetWindows -ErrorAction SilentlyContinue) {
            Say '  node did not exit within 2 min - forcing it.' 'Yellow'
            Get-Process DigiAssetWindows -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        }
        Start-Sleep -Seconds 2
    }

    foreach ($f in $Files) {
        $dst = Join-Path $DigiAssetDir $f
        if (Test-Path $dst) { Copy-Item -LiteralPath $dst -Destination "$dst.bak" -Force -ErrorAction SilentlyContinue }
        Copy-Item -Path $downloaded[$f] -Destination $dst -Force
        # Lock it, then check what is ACTUALLY in place before anything runs it.
        Lock-AdminFile $dst
        if (-not (Test-Exe $dst) -or (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower() -ne $sums[$f]) {
            if (Test-Path "$dst.bak") { Copy-Item -LiteralPath "$dst.bak" -Destination $dst -Force -ErrorAction SilentlyContinue }
            throw "$f in place does not match its signed checksum after the copy - rolled back to the previous version."
        }
        Say "  updated $f" 'Green'
    }
    Update-WebAssets $DigiAssetDir $Repo
    Set-InstalledTag $tag
    $installedOk = $true
} finally {
    foreach ($t in $disabled) { try { Enable-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue | Out-Null } catch {} }
    Remove-Item $pauseFile -Force -ErrorAction SilentlyContinue
    try { Remove-TreeSafe $tmp } catch {}
}

# Restart the node now (the re-enabled tasks also keep it up on future boots/logons).
$node = Join-Path $DigiAssetDir 'DigiAssetWindows.exe'
if (Test-Path $node) {
    Say "Restarting the node..."
    Start-Process -FilePath $node -WorkingDirectory $DigiAssetDir -WindowStyle Normal
}
if ($installedOk) { Say ("Done - node updated to $tag.") 'Green' }
