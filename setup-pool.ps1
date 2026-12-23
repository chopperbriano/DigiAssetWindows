<#
.SYNOPSIS
    One-command DigiStamp POOL deployment for Windows. Rebuild a whole pool host
    (node stack + pool server + HTTPS website + auto-start) in a single command.

.DESCRIPTION
    Run this in an Administrator PowerShell. It:
      1. Ensures the node stack is installed (DigiByte + IPFS + node) by running
         the standard node installer (setup-digiasset.ps1) if it isn't already.
      2. Downloads DigiAssetPoolServer.exe into C:\DigiAssetWindows.
      3. Writes pool.cfg (reusing the DigiByte RPC creds), payouts OFF by default.
      4. Stands up the Caddy HTTPS website for your domain.
      5. Installs start/backup helpers and the pool watchdog (pool-autostart.ps1):
         after every sign-in it starts DigiByte -> IPFS -> node -> pool -> website
         in order and keeps the pool running.
      6. Starts the stack.

    Node data lives in C:\DigiAssetWindows; DigiByte lives in C:\DigiByte.

.EXAMPLE
    # interactive (prompts for payout, treasury, domain)
    iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-pool.ps1 -OutFile "$env:TEMP\setup-pool.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-pool.ps1"

    # unattended
    powershell -ExecutionPolicy Bypass -File .\setup-pool.ps1 -PayoutAddress dgb1... -TreasuryAddress dgb1... -Domain pool.example.com
#>
[CmdletBinding()]
param(
    [string]$PayoutAddress   = '',   # your node's payout address (passed to the node installer)
    [string]$TreasuryAddress = '',   # pool's public donation/treasury address (shown on the site)
    [string]$Domain          = '',   # pool domain with an A record -> this box (blank = skip website)
    [switch]$SkipNodeInstall,        # skip step 1 if the node stack is already installed
    [string]$Root            = 'C:\DigiAssetWindows',
    [string]$DigiByteDir     = 'C:\DigiByte'
)
$ErrorActionPreference = 'Stop'
# IPFS (kubo) answers 403 Forbidden to a POST whose User-Agent starts with "Mozilla" (its
# guard against web pages calling the API), and Windows PowerShell's default User-Agent
# does - so every web call here identifies itself as this script instead.
$PSDefaultParameterValues['Invoke-RestMethod:UserAgent'] = 'DigiAssetWindows-scripts'
$PSDefaultParameterValues['Invoke-WebRequest:UserAgent'] = 'DigiAssetWindows-scripts'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$SCRIPT_VERSION = '1.3.0'
$Repo = 'https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master'
$Rel  = 'https://github.com/chopperbriano/DigiAssetWindows/releases/latest/download'

function Say($m,$c='Gray'){ Write-Host $m -ForegroundColor $c }
function Step($n,$m){ Write-Host ''; Write-Host "[$n] $m" -ForegroundColor Cyan }
function Get-File($url,$dest){ Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing }
function Read-Conf($path){
    $h=@{}; if(Test-Path $path){ foreach($l in Get-Content $path){ $t=$l.Trim()
        if($t -eq '' -or $t.StartsWith('#')){continue}; $i=$t.IndexOf('=')
        if($i -gt 0){ $h[$t.Substring(0,$i).Trim()]=$t.Substring($i+1).Trim() } } }
    return $h
}
# Best-effort DigiByte RPC call using the pool box's own digibyte.conf creds.
# Returns the parsed .result, or $null if RPC/wallet isn't ready.
function Invoke-DgbRpc($method, $params='[]'){
    try {
        $c = Read-Conf (Join-Path $DigiByteDir 'digibyte.conf')
        if (-not $c['rpcuser']) { return $null }
        $port = if ($c['rpcport']) { $c['rpcport'] } else { '14022' }
        $b64  = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($c['rpcuser']):$($c['rpcpassword'])"))
        $body = '{"jsonrpc":"1.0","id":"pool","method":"'+$method+'","params":'+$params+'}'
        return (Invoke-RestMethod -Uri "http://127.0.0.1:$port" -Method Post -ContentType 'text/plain' -Headers @{Authorization="Basic $b64"} -TimeoutSec 15 -Body $body).result
    } catch { return $null }
}

# --- Elevate (all steps need admin) ---------------------------------------
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    if ($PSCommandPath) {
        Say 'Pool setup needs Administrator - approve the UAC prompt that appears...' 'Yellow'
        $fwd = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
        if ($PayoutAddress)   { $fwd += " -PayoutAddress `"$PayoutAddress`"" }
        if ($TreasuryAddress) { $fwd += " -TreasuryAddress `"$TreasuryAddress`"" }
        if ($Domain)          { $fwd += " -Domain `"$Domain`"" }
        if ($SkipNodeInstall) { $fwd += ' -SkipNodeInstall' }
        Start-Process powershell.exe -Verb RunAs -ArgumentList $fwd; return
    } else { throw 'Run this in an elevated (Administrator) PowerShell.' }
}

Say '==============================================================' 'Cyan'
Say " DigiStamp POOL setup for Windows   (v$SCRIPT_VERSION)" 'Cyan'
Say '==============================================================' 'Cyan'
Say " Node data : $Root" 'Gray'
Say " DigiByte  : $DigiByteDir" 'Gray'
$tmp = $env:TEMP
if (-not (Test-Path $Root)) { New-Item -ItemType Directory -Force -Path $Root | Out-Null }

# --- 1. Node stack ---------------------------------------------------------
Step 1 'Node stack (DigiByte + IPFS + node)'
$nodeExe = Join-Path $Root 'DigiAssetWindows.exe'
if ($SkipNodeInstall -or (Test-Path $nodeExe)) {
    Say '  node stack already present - skipping node install.' 'Green'
} else {
    Say '  installing the node stack via the standard node installer...' 'White'
    $ni = Join-Path $tmp 'setup-digiasset.ps1'
    Get-File "$Repo/setup-digiasset.ps1" $ni
    $niArg = "-NoProfile -ExecutionPolicy Bypass -File `"$ni`""
    if ($PayoutAddress) { $niArg += " -PayoutAddress `"$PayoutAddress`"" }
    # Point the pool box's OWN node at THIS pool (local, on the raw pool port),
    # not the public digistamp default, and skip the interactive wallet-encrypt
    # prompt so the pool setup stays unattended. (B-INST6)
    $niArg += " -PoolServer `"http://127.0.0.1:14028`" -NoEncryptPrompt"
    Start-Process powershell.exe -ArgumentList $niArg -Wait
    if (-not (Test-Path $nodeExe)) { throw "Node install did not produce $nodeExe. Fix the node install, then re-run with -SkipNodeInstall." }
}

# --- 2. Pool server exe ----------------------------------------------------
Step 2 'DigiAssetPoolServer.exe'
Get-File "$Rel/DigiAssetPoolServer.exe" (Join-Path $Root 'DigiAssetPoolServer.exe')
Say '  + DigiAssetPoolServer.exe (latest release)' 'Green'

# --- 3. pool.cfg -----------------------------------------------------------
Step 3 'pool.cfg'
$poolCfg = Join-Path $Root 'pool.cfg'
if (Test-Path $poolCfg) {
    Say '  pool.cfg already exists - leaving it untouched.' 'Yellow'
} else {
    $c = Read-Conf (Join-Path $DigiByteDir 'digibyte.conf')
    $ru = $c['rpcuser']; $rp = $c['rpcpassword']
    $rport = if ($c['rpcport']) { $c['rpcport'] } else { '14022' }
    if (-not $ru -or -not $rp) { Say '  WARNING: could not read RPC creds from digibyte.conf - edit rpcuser/rpcpassword in pool.cfg by hand.' 'Yellow' }
    if (-not $TreasuryAddress) {
        # The donation address should be OWNED BY the pool wallet so donations land
        # directly in the wallet payouts spend from (one pot, no manual sweeping) and
        # the website + pool exe show the same balance. Generate it from the wallet.
        $TreasuryAddress = Invoke-DgbRpc 'getnewaddress' '["treasury"]'
        if ($TreasuryAddress) {
            Say "  generated a pool-wallet donation address: $TreasuryAddress" 'Green'
        } else {
            Say '  DigiByte RPC/wallet not ready to generate one yet. Set it AFTER DigiByte is up:' 'Yellow'
            Say '    1) & C:\DigiByte\daemon\digibyte-cli.exe -datadir=C:\DigiByte -conf=C:\DigiByte\digibyte.conf getnewaddress "treasury"' 'Gray'
            Say '    2) put that address in pooldonationaddress= in pool.cfg and restart the pool.' 'Gray'
            $TreasuryAddress = Read-Host '  Or paste a donation address now (blank = set it later)'
            if (-not $TreasuryAddress) { $TreasuryAddress = 'SET_ME_FROM_getnewaddress' }
        }
    }
    $lines = @(
        '# DigiAssetPoolServer config (written by setup-pool.ps1)',
        'poolport=14028',
        'pooldbpath=pool.db',
        'ipfspath=http://localhost:5001/api/v0/',
        '',
        '# DigiByte Core RPC (copied from digibyte.conf)',
        "rpcuser=$ru",
        "rpcpassword=$rp",
        "rpcport=$rport",
        '',
        '# Donation address - OWNED BY the pool wallet (getnewaddress), so donations',
        '# fund payouts directly and the site + pool exe show the same balance.',
        "pooldonationaddress=$TreasuryAddress",
        'pooladdrapiprefix=https://digiexplorer.info/api/address/',
        'poolexplorertxprefix=https://digiexplorer.info/tx/',
        '',
        '# Payouts OFF until you fund a wallet + smoke-test (POOL-SETUP.md step 6).',
        'poolpayouts=0',
        'poolpayoutpercent=10',
        'poolpayoutperiodhours=24',
        '',
        '# If the pool wallet is ENCRYPTED, set the passphrase here so the pool can',
        '# unlock it just for each payout batch and re-lock immediately after.',
        '# Leave blank for an unencrypted wallet. Keep this file readable only by you.',
        'poolwalletpassphrase='
    )
    Set-Content -Path $poolCfg -Value $lines -Encoding ASCII
    # pool.cfg holds the RPC password + wallet passphrase - lock to SYSTEM +
    # Administrators (SIDs, so it holds on non-English Windows). (B-INST7)
    try { icacls $poolCfg /inheritance:r /grant:r '*S-1-5-18:(F)' '*S-1-5-32-544:(F)' 2>&1 | Out-Null } catch {}
    Say "  + pool.cfg (treasury=$TreasuryAddress, payouts OFF)" 'Green'
}

# --- 4. Caddy HTTPS website ------------------------------------------------
Step 4 'HTTPS website (Caddy)'
if (-not $Domain) {
    Say '  Nodes connect over HTTPS. Enter your pool domain (an A record must already' 'Gray'
    Say '  point it at this box). Leave blank to skip and set it up later.' 'Gray'
    $Domain = Read-Host '  Pool domain (e.g. pool.example.com)'
}
if ($Domain) {
    $deploy = Join-Path $Root 'deploy'
    New-Item -ItemType Directory -Force -Path (Join-Path $deploy 'site\fonts') | Out-Null
    foreach ($rel in 'setup-caddy.ps1','Caddyfile','site/index.html','site/favicon.svg','site/qrcode.min.js',
                    'site/fonts/space-grotesk.woff2','site/fonts/inter.woff2','site/fonts/jetbrains-mono.woff2',
                    'site/fonts/OFL-spacegrotesk.txt','site/fonts/OFL-inter.txt','site/fonts/OFL-jetbrainsmono.txt') {
        try { Get-File "$Repo/pool/deploy/$rel" (Join-Path $deploy ($rel -replace '/','\')) } catch { Say "  (could not fetch $rel)" 'Yellow' }
    }
    Start-Process powershell.exe -ArgumentList ("-NoProfile -ExecutionPolicy Bypass -File `"$($deploy)\setup-caddy.ps1`" -Domain `"$Domain`" -PoolPort 14028") -Wait
    Say "  Caddy configured for https://$Domain" 'Green'
} else {
    Say '  skipped - run pool\deploy\setup-caddy.ps1 later. Nodes need HTTPS to join.' 'Yellow'
}

# --- 5. Operational helpers + auto-start -----------------------------------
Step 5 'Start/backup helpers + auto-start at logon'
foreach ($f in 'start-digistamp.ps1','backup-digistamp.ps1','pool-autostart.ps1') {
    try { Get-File "$Repo/pool/deploy/$f" (Join-Path $Root $f); Say "  + $f" 'Green' } catch { Say "  (could not fetch $f)" 'Yellow' }
}
$startPs = Join-Path $Root 'start-digistamp.ps1'
# The "DigiStampPool" watchdog: after every sign-in it starts the pool once DigiByte,
# IPFS and the node are up (however long DigiByte takes), keeps it and the website up,
# and checks auto-login. It asks before each change.
$autoPs = Join-Path $Root 'pool-autostart.ps1'
if (Test-Path $autoPs) {
    try { & $autoPs -Root $Root } catch { Say "  pool-autostart reported: $($_.Exception.Message)" 'Yellow' }
} else { Say '  could not set up auto-start - run pool\deploy\pool-autostart.ps1 later.' 'Yellow' }

# --- 6. Start now ----------------------------------------------------------
Step 6 'Starting the pool stack'
if (Test-Path $startPs) {
    try { & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $startPs -Root $Root } catch { Say "  start-digistamp reported: $($_.Exception.Message)" 'Yellow' }
}

# --- 7. Smoke test (prove the exe AND the website are actually up) ---------
Step 7 'Smoke test'
Start-Sleep -Seconds 5   # let processes bind their ports
function Check($name, $ok, $note) { if ($ok) { Say ("  [OK]   $name") 'Green' } else { Say ("  [FAIL] $name $note") 'Yellow' } }

# DigiByte RPC
$dc = Read-Conf (Join-Path $DigiByteDir 'digibyte.conf'); $dgbOk = $false
if ($dc['rpcuser'] -and $dc['rpcpassword']) {
    try {
        $b64 = [Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($dc['rpcuser']):$($dc['rpcpassword'])"))
        $null = Invoke-RestMethod -Uri 'http://127.0.0.1:14022' -Method Post -ContentType 'text/plain' -Headers @{Authorization="Basic $b64"} -TimeoutSec 6 -Body '{"jsonrpc":"1.0","id":"t","method":"getblockcount","params":[]}'; $dgbOk = $true
    } catch {}
}
Check 'DigiByte RPC (14022)' $dgbOk '- wallet may still be starting/verifying'

# IPFS
$ipfsOk = $false; try { $null = Invoke-WebRequest 'http://127.0.0.1:5001/api/v0/version' -Method Post -UseBasicParsing -TimeoutSec 5; $ipfsOk = $true } catch {}
Check 'IPFS API (5001)' $ipfsOk '- start IPFS Desktop'

# Pool exe + its local HTTP API
Check 'Pool exe (DigiAssetPoolServer) running' ([bool](Get-Process DigiAssetPoolServer -ErrorAction SilentlyContinue)) '- check its window'
$poolHttp = $false; try { $null = Invoke-WebRequest 'http://127.0.0.1:14028/nodes.json' -UseBasicParsing -TimeoutSec 6; $poolHttp = $true } catch {}
Check 'Pool API (127.0.0.1:14028)' $poolHttp '- pool exe not serving yet'

# Website (Caddy)
if ($Domain) {
    Check 'Caddy website process' ([bool](Get-Process caddy -ErrorAction SilentlyContinue)) '- re-run setup-caddy.ps1'
    $siteOk = $false; try { $siteOk = ((Invoke-WebRequest "https://$Domain/" -UseBasicParsing -TimeoutSec 12).StatusCode -eq 200) } catch {}
    Check "Website https://$Domain" $siteOk '- needs DNS + 80/443 forwarded; also test from OUTSIDE your LAN'
}

Write-Host ''
Say '===================== POOL SETUP DONE =====================' 'Green'
Say " Pool config : $poolCfg" 'White'
if ($Domain) { Say " Website     : https://$Domain/" 'White' }
Say ' Payouts are OFF. To go live: fund the pool wallet, set poolpayouts=1 in' 'White'
Say ' pool.cfg, restart the pool, then use [P] preview / [E] execute in its dashboard.' 'White'
Say ' Router: forward 80+443 (website), 4001 TCP/UDP (hosting), 12024 TCP (DigiByte).' 'White'
Say ' Full guide: POOL-SETUP.md' 'Gray'
Write-Host ''
if ([Environment]::UserInteractive) { try { Read-Host 'Press Enter to close' | Out-Null } catch {} }
