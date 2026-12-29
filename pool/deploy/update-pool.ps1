<#
.SYNOPSIS
    Update a DigiStamp POOL box in one step: refresh the pool deploy scripts,
    pull the latest node + pool exes from the GitHub release, then start the
    stack (node + pool + Caddy website, with a website health-check/restart).

.DESCRIPTION
    Run this on the pool machine. It:
      1. downloads the current deploy scripts (start-digistamp, verify-pool-stack,
         setup-caddy, backup-digistamp, pool-autostart) and update-binaries.ps1
         from master (and says so if the auto-start watchdog is not installed),
      2. runs update-binaries.ps1 -Force -IncludePool to swap in the latest
         DigiAssetWindows.exe + DigiAssetPoolServer.exe (+ cli) from the release, and
      3. runs start-digistamp.ps1 to bring the stack up and heal the website
         (skip with -NoStart).

    Self-elevates. The exes come from the release; the .ps1 scripts come from
    master (they are not shipped as release assets).

.PARAMETER Root     Pool box data folder (default C:\DigiAssetWindows).
.PARAMETER NoStart  Update files only; do not start/heal the stack afterward.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\update-pool.ps1
.EXAMPLE
    # bootstrap one-liner (fetch this script, then run it):
    iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/pool/deploy/update-pool.ps1 -OutFile "$env:TEMP\update-pool.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-pool.ps1"
#>
[CmdletBinding()]
param(
    [string]$Root = 'C:\DigiAssetWindows',
    [string]$CaddyDir = 'C:\DigiStampPool',   # where Caddy serves the site from
    [switch]$NoStart
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$RawBase = 'https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master'

function Say($m, $c = 'Gray') { Write-Host $m -ForegroundColor $c }

# Elevation: updating exes + restarting the Caddy task needs admin.
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        $a = "-ExecutionPolicy Bypass -File `"$PSCommandPath`" -Root `"$Root`""
        if ($NoStart) { $a += ' -NoStart' }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $a
        return
    }
    throw 'Run this in an elevated (Administrator) PowerShell.'
}

# Download one raw file to a destination, creating its folder, with a short retry.
function Get-Raw($rel, $dst) {
    $url = "$RawBase/$rel"
    $dir = Split-Path -Parent $dst
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    for ($i = 1; $i -le 3; $i++) {
        try { Invoke-WebRequest -Uri $url -OutFile $dst -UseBasicParsing -TimeoutSec 60; Say "  updated $(Split-Path -Leaf $dst)" 'Green'; return }
        catch { Start-Sleep -Seconds (2 * $i) }
    }
    throw "Could not download $rel"
}

Say "=== Update DigiStamp pool box  ($Root) ===" 'Cyan'
if (-not (Test-Path $Root)) { throw "Pool folder not found: $Root (pass -Root)." }
$deploy = Join-Path $Root 'pool\deploy'

# 1) Refresh the scripts from master.
Say "Refreshing scripts..." 'White'
Get-Raw 'node/update-binaries.ps1'          (Join-Path $Root   'update-binaries.ps1')
Get-Raw 'pool/deploy/start-digistamp.ps1'   (Join-Path $deploy 'start-digistamp.ps1')
Get-Raw 'pool/deploy/verify-pool-stack.ps1' (Join-Path $deploy 'verify-pool-stack.ps1')
Get-Raw 'pool/deploy/verify-peers.ps1'      (Join-Path $deploy 'verify-peers.ps1')
Get-Raw 'pool/deploy/add-peer.ps1'          (Join-Path $deploy 'add-peer.ps1')
Get-Raw 'pool/deploy/provision-peer-pool.ps1' (Join-Path $deploy 'provision-peer-pool.ps1')
Get-Raw 'pool/deploy/diagnose-website.ps1'  (Join-Path $deploy 'diagnose-website.ps1')
Get-Raw 'pool/deploy/setup-caddy.ps1'       (Join-Path $deploy 'setup-caddy.ps1')
Get-Raw 'pool/deploy/Caddyfile'             (Join-Path $deploy 'Caddyfile')
# setup-caddy.ps1 copies deploy\site over the live site, so a stale copy here would undo the
# live refresh below the next time it runs.
# Every file of the site, not just the page: a page that needs a new file (an icon, the QR script) would
# otherwise go live without it. Add a file here when site/ gains one.
$siteFiles = @('index.html', 'favicon.svg', 'qrcode.min.js',
               'fonts/space-grotesk.woff2', 'fonts/inter.woff2', 'fonts/jetbrains-mono.woff2',
               'fonts/OFL-spacegrotesk.txt', 'fonts/OFL-inter.txt', 'fonts/OFL-jetbrainsmono.txt')
foreach ($f in $siteFiles) { Get-Raw "pool/deploy/site/$f" (Join-Path $deploy ("site\" + ($f -replace '/', '\'))) }
Get-Raw 'pool/deploy/backup-digistamp.ps1'  (Join-Path $deploy 'backup-digistamp.ps1')
Get-Raw 'pool/deploy/pool-autostart.ps1'    (Join-Path $deploy 'pool-autostart.ps1')
# The watchdog task runs <Root>\pool-autostart.ps1; keep that copy current too (the
# running watchdog picks the new one up at the next sign-in).
$autoTask = Get-ScheduledTask -TaskName 'DigiStampPool' -ErrorAction SilentlyContinue
if ($autoTask -and "$($autoTask.Actions[0].Arguments)" -match 'pool-autostart') {
    Get-Raw 'pool/deploy/pool-autostart.ps1' (Join-Path $Root 'pool-autostart.ps1')
} else {
    Say "  NOTE: this pool does not have the auto-start watchdog yet, so a reboot can leave it down." 'Yellow'
    Say "  Install it (asks before each change):  powershell -ExecutionPolicy Bypass -File `"$deploy\pool-autostart.ps1`"" 'Yellow'
}

# Caddyfile DRIFT CHECK.
#
# The line above refreshes the TEMPLATE in the deploy folder, but Caddy does not read that -
# setup-caddy.ps1 resolves the template (substituting domain, ports, site root) into
# $CaddyDir\Caddyfile, and that resolved copy is what runs. Nothing here regenerates it, so a
# template that gains a new proxied route never reaches the live proxy.
#
# That is not hypothetical: /peer/* was added to the template's @api matcher for pool-to-pool
# federation, the live Caddyfile predated it, and every /peer/ request 404'd while
# /pool/stats.json, /nodes.json, /map.json and /bad.json all answered fine. Pools could not
# have discovered each other no matter what the pool binary did.
#
# Detect it rather than silently regenerate: rewriting the resolved file means restarting the
# proxy, which is not something a binary update should do behind the operator's back.
$liveCaddyfile = Join-Path $CaddyDir 'Caddyfile'
$tmplCaddyfile = Join-Path $deploy 'Caddyfile'
if ((Test-Path $liveCaddyfile) -and (Test-Path $tmplCaddyfile)) {
    try {
        $tmplRoutes = @()
        foreach ($m in [regex]::Matches((Get-Content $tmplCaddyfile -Raw), '/[A-Za-z0-9._*/-]+')) { $tmplRoutes += $m.Value }
        $tmplRoutes = $tmplRoutes | Where-Object { $_ -match '^/' } | Sort-Object -Unique
        $liveRaw = Get-Content $liveCaddyfile -Raw
        $missing = @($tmplRoutes | Where-Object { $liveRaw -notmatch [regex]::Escape($_) })
        if ($missing.Count -gt 0) {
            Say "  WARNING: the live Caddyfile is missing route(s) the template now proxies:" 'Red'
            $missing | ForEach-Object { Say "    $_" 'Red' }
            Say "  Requests to those paths will 404 even though the pool serves them." 'Yellow'
            Say "  Fix (regenerates + validates + reloads):" 'Yellow'
            Say "    powershell -ExecutionPolicy Bypass -File `"$deploy\setup-caddy.ps1`"" 'Gray'
        } else {
            Say "  live Caddyfile proxies every route the template expects." 'Green'
        }
    } catch { Say "  (could not compare Caddyfile routes: $($_.Exception.Message))" 'Yellow' }
}

# Refresh the LIVE website page (Caddy serves it straight from disk, so the new
# page is live on the next request - no restart needed).
$liveSite = Join-Path $CaddyDir 'site'
if (Test-Path $liveSite) {
    foreach ($f in $siteFiles) { Get-Raw "pool/deploy/site/$f" (Join-Path $liveSite ($f -replace '/', '\')) }
    Say "  live website refreshed at $liveSite ($($siteFiles -join ', '))" 'Green'
} else {
    Say "  ($liveSite not found - skipping live site refresh; pass -CaddyDir if it's elsewhere)" 'Yellow'
}

# 2) Update the exes (node + pool) from the latest release. Run INLINE (& ) so
#    its progress shows in THIS window - a separate -Wait window looked "hung".
Say "Updating binaries (node + pool) from the latest release..." 'White'
$ub = Join-Path $Root 'update-binaries.ps1'
try { & $ub -Force -IncludePool }
catch { Say "  update-binaries reported: $($_.Exception.Message)" 'Yellow' }

# 3) Start the stack + restart the website, unless -NoStart. Run start-digistamp
#    LAST and inline: it launches node/pool/website in their own windows and then
#    exits, which ends this script too - so nothing sits open when it's done.
if ($NoStart) {
    Say "`nFiles updated. -NoStart given, so the stack was not started." 'Green'
    Say "Start it with:  $deploy\start-digistamp.ps1   (add -WebsiteOnly to just restart the site)" 'Gray'
    exit 0
}
Say "`nBinaries + scripts updated. Starting the stack + website now..." 'Green'
$sd = Join-Path $deploy 'start-digistamp.ps1'
& $sd   # starts everything in its own windows, then exits (which ends this script)
