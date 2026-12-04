<#
.SYNOPSIS
    Stage the release assets for a win.<N> release and generate SHA256SUMS.

.DESCRIPTION
    Collects every published asset (listed in $Assets below) from a completed
    Release build, regenerates web.zip from the repo's web\ folder, and writes a
    SHA256SUMS file over all of them. Prints the `gh release create` command to
    run next.

    SHA256SUMS lists every asset's hash and is signed with the release key
    (SHA256SUMS.sig, tools\release-key.ps1). Nodes install nothing from a release
    whose signature does not verify, so swapping files on GitHub is not enough to
    push code to them: that also takes the private key, which stays on this PC.

    Its first line names the release: "# release v<version>-win.<N>". Nodes
    (setup 2.46+, update-node 1.3+, update-binaries 2.7+) only use a signed
    SHA256SUMS whose release line equals the tag they downloaded it from, and never
    a release older than the one installed - so an old signed SHA256SUMS can't be
    re-published under a new tag to roll nodes back. sha256sum -c, and the parsers
    in older nodes, skip lines starting with '#'. The tag is read from the staged
    binary (or -Tag); the release MUST then be created with exactly that tag.

    Generating it here rather than by hand is the point: nodes refuse a release
    without a valid signature (and, after win.155, without the release line), so a
    hand-made or unsigned SHA256SUMS means no node updates at all.

    web.zip is regenerated rather than copied from build\: build\web.zip is not
    produced by CMake and has gone stale before, which would have silently shipped
    an old web console.

.PARAMETER OutDir   Where to stage (default: .\release-staging).
.PARAMETER Config   Build configuration to collect from (default: Release).
.PARAMETER Tag      Release tag to sign SHA256SUMS for (default: v<version read from
                    the staged DigiAssetWindows.exe>). Must be v<x.y.z>-win.<N>.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\tools\stage-release.ps1
#>
[CmdletBinding()]
param(
    [string]$OutDir = '',
    [string]$Config = 'Release',
    [string]$Tag = ''
)
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $OutDir) { $OutDir = Join-Path $RepoRoot 'release-staging' }

# The three scripts that verify releases must carry the SAME public key, or some
# nodes would refuse a release the others accept. release-key.ps1 -Sign checks this
# too; failing here first saves building a staging folder for nothing.
& (Join-Path $RepoRoot 'tools\release-key.ps1') -CheckKeys
if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { throw 'the release public key differs between the scripts - see above' }

# name -> path relative to the repo root. Keep this list in step with what the
# release actually publishes: a missing asset makes the documented
# /releases/latest/download/<file> URL 404 for everyone.
$Assets = [ordered]@{
    'DigiAssetWindows.exe'     = "build\src\$Config\DigiAssetWindows.exe"
    'DigiAssetWindows-cli.exe' = "build\cli\$Config\DigiAssetWindows-cli.exe"
    'DigiAssetPoolServer.exe'  = "build\pool\$Config\DigiAssetPoolServer.exe"
    'example.cfg'              = 'example.cfg'
    'seed-digibyte.ps1'        = 'snapshots\seed-digibyte.ps1'
    # The scripts nodes update themselves from. They come from the SIGNED release
    # (setup-digiasset.ps1 checks SHA256SUMS.sig), so they ship here, not via master.
    'setup-digiasset.ps1'      = 'setup-digiasset.ps1'
    'monitor-node.ps1'         = 'node\monitor-node.ps1'
    'stop-node.ps1'            = 'node\stop-node.ps1'
    'update-node.ps1'          = 'node\update-node.ps1'
    'update-binaries.ps1'      = 'node\update-binaries.ps1'
    'memwatch.ps1'             = 'node\memwatch.ps1'
}

Write-Host "Staging release assets -> $OutDir" -ForegroundColor Cyan
if (Test-Path $OutDir) { Get-ChildItem $OutDir -Force | Remove-Item -Recurse -Force }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$missing = @()
foreach ($name in $Assets.Keys) {
    $src = Join-Path $RepoRoot $Assets[$name]
    if (-not (Test-Path $src)) { $missing += "$name  (expected at $($Assets[$name]))"; continue }
    Copy-Item $src (Join-Path $OutDir $name) -Force
}
if ($missing.Count -gt 0) {
    Write-Host 'MISSING assets - build Release first:' -ForegroundColor Red
    $missing | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
    throw 'refusing to stage an incomplete release'
}

# Rebuild web.zip from source every time (see note above).
$webSrc = Join-Path $RepoRoot 'web'
if (-not (Test-Path $webSrc)) { throw "web\ not found at $webSrc" }
Compress-Archive -Path $webSrc -DestinationPath (Join-Path $OutDir 'web.zip') -CompressionLevel Optimal
Write-Host '  web.zip regenerated from web\' -ForegroundColor Green

# Read the version back from the binary that will actually ship, rather than from
# CMakeLists - this catches a stale build being staged against a bumped WIN_BUILD.
# It becomes the release tag SHA256SUMS is signed for.
$exe = Join-Path $OutDir 'DigiAssetWindows.exe'
$bytes = [System.IO.File]::ReadAllBytes($exe)
$text = [System.Text.Encoding]::ASCII.GetString($bytes)
$m = [regex]::Match($text, '\d+\.\d+\.\d+-win\.\d+')
$ver = if ($m.Success) { $m.Value } else { 'UNKNOWN' }
if (-not $Tag) {
    if ($ver -eq 'UNKNOWN') { throw 'could not read a version out of the staged exe - pass -Tag v<x.y.z>-win.<N>' }
    $Tag = "v$ver"
}
if ($Tag -notmatch '^v\d+(\.\d+){1,3}-win\.\d+$') { throw "-Tag '$Tag' is not v<x.y.z>-win.<N> - nodes only accept release tags of that form" }
if ($ver -ne 'UNKNOWN' -and $Tag -ne "v$ver") { Write-Host "WARNING: -Tag $Tag differs from the staged exe's version $ver." -ForegroundColor Yellow }

# sha256sum-compatible: "<hash>  <filename>", two spaces, sorted for a stable diff,
# after the "# release <tag>" line (see the header: sha256sum and older nodes skip
# '#' lines; 2.46+ nodes require it to equal the tag they download from).
#
# Written with LF line endings via WriteAllText, NOT Set-Content: on Windows that
# emits CRLF, and coreutils sha256sum then takes the trailing \r as part of the
# FILENAME - every line fails with "No such file or directory" while the hashes are
# perfectly correct. The published instructions say to run `sha256sum -c SHA256SUMS`,
# so the file has to work on the tools people actually verify with.
$lines = @("# release $Tag") + @(Get-ChildItem $OutDir -File | Sort-Object Name | ForEach-Object {
    "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower(), $_.Name
})
[System.IO.File]::WriteAllText(
    (Join-Path $OutDir 'SHA256SUMS'),
    (($lines -join "`n") + "`n"),
    (New-Object System.Text.ASCIIEncoding))

# Windows Defender (AMSI) judges a PowerShell script as a whole, and setup-digiasset.ps1
# legitimately does things malware also does (Defender exclusions for the DigiByte
# installer, ACL changes, deletes). setup 2.46 was once flagged as "malicious content"
# during development - which on a node means the maintenance task is blocked and
# never updates again. So every staged script is scanned here, with this PC's
# Defender, and a flagged one stops the release. (Report a real false positive to
# Microsoft; don't obfuscate.)
try {
    Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class StageAmsi {
  [DllImport("amsi.dll", CharSet=CharSet.Unicode)] static extern int AmsiInitialize(string appName, out IntPtr ctx);
  [DllImport("amsi.dll", CharSet=CharSet.Unicode)] static extern int AmsiScanString(IntPtr ctx, string s, string name, IntPtr session, out int result);
  public static int Scan(string s, string name) { IntPtr c; if (AmsiInitialize("PowerShell", out c) != 0) return -1; int r; if (AmsiScanString(c, s, name, IntPtr.Zero, out r) != 0) return -1; return r; }
}
'@ -ErrorAction Stop
    $flagged = @()
    foreach ($ps in @(Get-ChildItem $OutDir -Filter '*.ps1' -File)) {
        $r = [StageAmsi]::Scan([IO.File]::ReadAllText($ps.FullName), $ps.Name)
        if ($r -lt 0) { Write-Host "  (AMSI not available - $($ps.Name) not scanned)" -ForegroundColor Yellow }
        elseif ($r -ge 32768) { $flagged += $ps.Name }
    }
    if ($flagged.Count) { throw "Windows Defender flags $($flagged -join ', ') as malicious - nodes would refuse to run it. Not staging." }
    Write-Host '  scripts pass the Windows Defender (AMSI) scan' -ForegroundColor Green
} catch { if ($_.Exception.Message -match 'flags') { throw } else { Write-Host "  (AMSI scan skipped: $($_.Exception.Message))" -ForegroundColor Yellow } }

# Sign SHA256SUMS with the release key (tools\release-key.ps1). Nodes refuse a
# release without a valid SHA256SUMS.sig, so an unsigned staging is an error.
& (Join-Path $RepoRoot 'tools\release-key.ps1') -Sign (Join-Path $OutDir 'SHA256SUMS')
if (-not (Test-Path (Join-Path $OutDir 'SHA256SUMS.sig'))) { throw 'SHA256SUMS was not signed - nodes would refuse this release' }

Write-Host ''
Write-Host 'Staged:' -ForegroundColor Cyan
Get-ChildItem $OutDir -File | Sort-Object Name | ForEach-Object { "  {0,-28} {1,10:N0}" -f $_.Name, $_.Length }
Write-Host ''
Write-Host "Version in the staged binary: $ver" -ForegroundColor Green
Write-Host "SHA256SUMS is signed for release: $Tag  (create the release with EXACTLY this tag, or nodes refuse it)" -ForegroundColor Green
Write-Host ''
Write-Host 'Next:' -ForegroundColor Cyan
Write-Host "  cd `"$OutDir`"" -ForegroundColor Gray
Write-Host "  gh release create $Tag --repo chopperbriano/DigiAssetWindows --title `"$Tag`" --notes `"...`" $((Get-ChildItem $OutDir -File | Sort-Object Name | ForEach-Object { $_.Name }) -join ' ')" -ForegroundColor Gray
