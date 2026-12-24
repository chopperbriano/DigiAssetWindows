# Pool server deployment (Caddy reverse proxy + landing page)

This folder sets up a public front end for `DigiAssetPoolServer.exe` using
[Caddy](https://caddyserver.com/):

- a **static landing page** (`site/index.html`) served at `https://<domain>/`
  that explains what the pool does and links to the GitHub repo, and
- an automatic **HTTPS reverse proxy** that forwards the pool's API routes
  (`/permanent/*`, `/list/*`, `/keepalive`, `/proof`, `/identity`, `/nodes.json`,
  `/map.json`, `/bad.json`, `/pool/stats.json`, `/peer/*`) to the local pool exe on
  port 14028, and `/pool/digidollar.json` to the node on the same box (its
  public `/api/digidollar.json`; nothing else of the node's web console is exposed).

Caddy obtains and renews the TLS certificate for you, so clients can use a clean
`https://pool.digistamp.co` URL instead of `http://host:14028`.

## Why a reverse proxy at all?

`DigiAssetPoolServer.exe` speaks plain HTTP on port 14028 and has no TLS and no
web page. Clients (`DigiAssetWindows`) default to `https://pool.digistamp.co`, so
something has to terminate TLS on 443 and forward to the exe. Caddy does that
with near-zero config and auto-certificates. It also lets a browser that visits
the domain see a friendly page instead of a 404 from the API.

```
browser / node ──HTTPS :443──► Caddy ──┬── "/" and other paths ──► site/index.html
                                        ├── /permanent, /list,  ──► 127.0.0.1:14028
                                        │   /keepalive, /proof,      (pool exe)
                                        │   /identity, /peer,
                                        │   *.json
                                        └── /pool/digidollar.json ► the node's web port
```

## Prerequisites

1. **A Windows server** running `DigiAssetPoolServer.exe` (poolport=14028).
2. **DNS**: an `A` record for your domain (e.g. `pool.digistamp.co`) pointing at
   the server's **public IP**.
3. **Ports**: inbound **TCP 80 and 443** reachable from the internet. Caddy needs
   80 for the Let's Encrypt HTTP challenge and 443 to serve HTTPS. (Port 14028
   does **not** need to be public — only Caddy talks to it, locally.)

## Usage

From an **elevated** PowerShell:

```powershell
cd pool\deploy
powershell -ExecutionPolicy Bypass -File .\setup-caddy.ps1
```

Options:

```powershell
.\setup-caddy.ps1 -Domain pool.example.com -PoolPort 14028 -InstallDir C:\DigiStampPool
```

The script will:

1. Download Caddy (windows/amd64) into `-InstallDir` (default `C:\DigiStampPool`).
2. Copy `site/`, create a **fixed cert store** (`<InstallDir>\caddydata`), and
   generate a resolved `Caddyfile` (fills in domain, port, path, storage).
3. `caddy validate` the config.
4. Open firewall rules for TCP 80 and 443.
5. Register a **scheduled task** (`DigiStampCaddy`) that runs Caddy **at boot and
   at logon**, with **no execution time limit** and auto-restart on failure, then
   starts it immediately.

Give it 10-30 seconds on first run to obtain the certificate, then visit
`https://<domain>/`.

> **Why the fixed cert store matters.** Caddy keeps its TLS cert + ACME account
> key in a *per-user* folder by default. The task runs as **SYSTEM**, so without
> a pinned store it uses the (empty) system profile and re-requests a cert every
> boot — the classic "works when I run `caddy` by hand, dies as a task". Pinning
> storage to `<InstallDir>\caddydata` means the SAME cert is reused by both. If
> you set this pool up before this change, **re-run `setup-caddy.ps1` once** to
> regenerate the Caddyfile + re-register the task.

## Managing it

```powershell
Start-ScheduledTask  -TaskName DigiStampCaddy    # start
Stop-ScheduledTask   -TaskName DigiStampCaddy    # stop
Unregister-ScheduledTask -TaskName DigiStampCaddy -Confirm:$false  # remove
```

Logs: Caddy writes to stdout; when run as a scheduled task, check Event Viewer or
run it manually once (`caddy run --config C:\DigiStampPool\Caddyfile`) to watch
certificate issuance live.

### `diagnose-website.ps1` — why is the site down?

If `https://<domain>/` times out or won't come up, run this on the pool box:

```powershell
powershell -ExecutionPolicy Bypass -File .\diagnose-website.ps1
```

It validates the Caddyfile, shows the task's last result, checks for a port
80/443 conflict, checks the inbound firewall, compares this box's public IP to
the domain's DNS A-record, and **runs Caddy in the foreground for ~10 s to
capture the real startup error** the scheduled task hides (usually an ACME/cert
failure because 80/443 aren't reachable from the internet, a bad Caddyfile, or a
port conflict). Fix the cause, then bring the site up with
`start-digistamp.ps1 -WebsiteOnly`.

### `verify-pool-stack.ps1` — full-stack health check

```powershell
powershell -ExecutionPolicy Bypass -File .\verify-pool-stack.ps1
```

Cross-checks that `digibyte.conf`, `config.cfg`, and `pool.cfg` agree on the RPC
handshake, confirms DigiByte Core is reachable + synced, that `txindex` (and any
optional service indexes) are enabled + current, and flags the **reindex trap**
(a persistent `reindex=1`). See the node docs for the full index discussion.

### `provision-peer-pool.ps1` — all-in-one new peer pool

```powershell
.\provision-peer-pool.ps1 -Domain yourpool.com -PeerUrl https://pool.digistamp.co
```

On a box that already has the base (`setup-digiasset.ps1`, DigiByte synced), this
does the rest in one shot: downloads the pool exe + scripts, writes a complete
`pool.cfg` (RPC creds from `digibyte.conf`, a treasury address from the wallet,
payouts on, discovery + peer wired), runs `setup-caddy.ps1` for your domain,
starts the stack, and runs `verify-peers.ps1`. Prompts for anything omitted and
prints the shared token + the exact `add-peer.ps1` line to run on the other pool.

### `add-peer.ps1` — wire this pool to an already-deployed peer

```powershell
powershell -ExecutionPolicy Bypass -File .\add-peer.ps1 -PeerUrl https://pool-b.digistamp.co -Token "<shared secret>"
```

One-step pairing: edits `pool.cfg` (`poolpeers` + `poolpeertoken` +
`poolpeerpayoutdedupe`, as clean whole-line values), ensures Caddy proxies
`/peer/*` (patches + reloads if needed), restarts the pool exe, and runs
`verify-peers.ps1`. Run it on **both** pools (each with the other's URL, the same
token). Prompts for anything not passed.

### `verify-peers.ps1` — test the link between peer-aware pools

```powershell
powershell -ExecutionPolicy Bypass -File .\verify-peers.ps1
```

For a **two-independent-pools** setup (see POOL-SETUP.md). Reads `pool.cfg` and
checks: this pool serves `/peer/*` locally, the `poolpeertoken` gates it (wrong
token -> 403), each peer is reachable over its public HTTPS URL **and its Caddy
proxies `/peer/*`** and the token matches, this pool's merged `network` view in
`stats.json`, and that the permanent lists are converging. Exit 1 on any hard
failure. Run it on each pool box after wiring the peers.

## Editing the landing page

Edit `site/index.html` here, re-run `setup-caddy.ps1` (it re-copies `site/`), or
copy the file straight into `<InstallDir>\site\`. Caddy serves changes
immediately — no restart needed.

## Starting the stack + backups

Two helper scripts (also in this folder) run the day-to-day operations. Copy them
next to your data, or run them in place with a `-Root` pointing at the data folder
(default `C:\DigiAssetWindows`, auto-falling-back to `C:\DigiAssetWindows` if that is where
this box's data already lives).

### `update-pool.ps1` — update the whole pool box in one step

Run on the pool box to bring everything current:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/pool/deploy/update-pool.ps1 -OutFile "$env:TEMP\update-pool.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-pool.ps1"
```

Self-elevates, then: refreshes the deploy scripts + `Caddyfile` from `master`,
refreshes the **live landing page** (every file of `site/`: `index.html`, `favicon.svg`,
`qrcode.min.js`) into `<CaddyDir>\site\` (default
`C:\DigiStampPool`; Caddy serves it on the next request — no restart), runs
`update-binaries.ps1 -Force -IncludePool` for the latest node + pool exes, and
runs `start-digistamp.ps1`. `-NoStart` updates files only; `-CaddyDir` points at
a non-default Caddy folder.

### `pool-autostart.ps1` — come back by itself after every reboot

Run once on the pool box (an Administrator PowerShell; it asks before each change):

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/pool/deploy/pool-autostart.ps1 -OutFile "$env:TEMP\pool-autostart.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\pool-autostart.ps1"
```

- **Checks Windows auto-login** and offers to open Microsoft's Sysinternals
  Autologon. DigiByte Core, IPFS Desktop, the node and the pool are desktop apps
  that start when the pool's user signs in. Without auto-login, a reboot
  (Windows Update does them by itself) leaves the pool down until someone signs in.
- **Checks the start-up tasks** for DigiByte, IPFS and the node (`DigiStampWallet`,
  `DigiStampNode`, from `setup-digiasset.ps1`) and for the website
  (`DigiStampCaddy`, from `setup-caddy.ps1`), and enables any that are disabled.
- **Installs the `DigiStampPool` watchdog**, replacing the old logon task that ran
  `start-digistamp.ps1`. That task gave DigiByte 5 minutes to answer and then quit
  without starting the pool, but a wallet verifying its blocks after a reboot can
  take longer. After every sign-in, the watchdog:
  1. waits, however long it takes, for DigiByte's RPC;
  2. waits for IPFS and the node, up to 10 minutes after DigiByte answers;
  3. starts `DigiAssetPoolServer.exe` in its own window;
  4. checks that the website (Caddy on 443) is listening and restarts it if not;
  5. keeps checking every 30 s, restarting a pool server that exits and the
     website if it stops listening.

  If the node's own start-up task didn't run, the watchdog starts it once. It
  stands aside while an update holds `supervisor.pause`, and backs off if the
  pool server crashes 5 times in 30 minutes.
- **On a pool box set up without `setup-digiasset.ps1`** (no `DigiStampWallet` /
  `DigiStampNode` tasks), nothing else starts DigiByte, IPFS or the node, so the
  watchdog (1.1.0 and later) does it: DigiByte first, then IPFS Desktop, then the
  node once both answer, then the pool server. It starts any of them again if it
  exits (backing off after 3 crashes in 30 minutes, 5 for the node). Install
  records how DigiByte and IPFS Desktop are running at that moment (program and
  arguments) in `C:\DigiAssetWindows\pool-autostart.json`, so run it while both
  are up. `stop-node.ps1` leaves `C:\DigiAssetWindows\stack.stopped`, which keeps
  the watchdog from starting anything until the next reboot; delete the file to
  start the stack again sooner. `stop-node.ps1 -DisableAutostart` removes the
  watchdog task as well.

Check it at any time, and especially after a reboot. The status shows when the
box booted versus when someone signed in, and whether each piece is up:

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\pool-autostart.ps1 -Mode Status
```

Log: `C:\DigiAssetWindows\logs\pool-autostart.log`.

### `start-digistamp.ps1` — start everything by hand

You start the **DigiByte Core Windows client (wallet) yourself**. Then run:

```powershell
powershell -ExecutionPolicy Bypass -File .\start-digistamp.ps1
```

Self-elevates, waits for DigiByte Core's RPC, checks the IPFS API, launches
`DigiAssetWindows.exe` and `DigiAssetPoolServer.exe` (each in its own window),
and **always restarts the Caddy website** — it stops the task + any stray
`caddy.exe`, starts the task, and waits for 443 (a task can show "Running" while
`caddy.exe` has actually died, so a plain "is it running?" check isn't enough).
It then **exits**, since everything runs in its own window. Use **`-WebsiteOnly`**
to skip Core/node/pool and just restart the site fast.

### `backup-digistamp.ps1` — rotated data backup

```powershell
powershell -ExecutionPolicy Bypass -File .\backup-digistamp.ps1
```

Copies the small, precious data (`pool.db` ledger/registrations, `config.cfg`,
`pool.cfg`, `local.db`) to `<Root>\backups\backup-<timestamp>\`, backs up the
DigiByte wallet via the `backupwallet` RPC, and keeps the newest 7 (`-Keep N`).
The big re-syncable `chain.db` is excluded unless you pass `-IncludeChain`.

**Best run while the apps are stopped** (SQLite snapshot is cleanest then). Starting
after a reboot is the `pool-autostart.ps1` watchdog's job (above). An older
"backup then start" logon task (`DigiStampBoot`) still works beside it, because
`start-digistamp.ps1` skips anything already running.

## Funding payouts (the live DigiStamp pool)

**The pool wallet is topped up by hand, on purpose.** DigiStamp keeps its money in two
separate wallets on two separate machines:

- **Treasury** — `dgb1qgr70fsm37c8d8dulc56whqegtqjelav6yx5754` (`pooldonationaddress`).
  DigiStamp's products send their fees here, and donations land here too. It lives
  in a wallet on a separate machine, **not** the pool server. The pool page shows its
  balance by reading a public explorer.
- **Pool wallet** — `DigiAssetWindows-Wallet` on the pool server (`poolrpcwallet`).
  Payouts to node hosts come **only** from this wallet.

The wallets are kept apart for security. The pool server is open to the internet
and keeps its wallet unlocked for automatic payouts, so it holds only a working
budget. The rest stays in the treasury, on a machine that isn't public. Nothing moves
DGB between the two automatically. Don't "fix" this by pointing `pooldonationaddress`
at a pool-wallet address.

**When payouts stop, check whether the pool wallet is empty before suspecting a bug.**
It is empty when you see any of these:

- In the pool window, **Spendable: 0.0000 DGB** in red.
- In the pool log, `Cannot execute: budget is 0 ... Fund the pool wallet (sweep DGB
  from the treasury)`.
- In `https://pool.digistamp.co/pool/stats.json`, `available` is 0, and `paidToHosts`
  has stopped growing.

**To top it up:**

1. On the pool server, get an address in the pool wallet. Read the RPC login from
   `config.cfg`, then:
   ```powershell
   $c=@{}; Get-Content C:\DigiAssetWindows\config.cfg | ? {$_ -match '^\s*([^#=]+)=(.*)$'} | % { $c[$matches[1].Trim()]=$matches[2].Trim() }
   $h=@{Authorization='Basic '+[Convert]::ToBase64String([Text.Encoding]::ASCII.GetBytes("$($c.rpcuser):$($c.rpcpassword)"))}
   (Invoke-RestMethod "http://127.0.0.1:14022/wallet/DigiAssetWindows-Wallet" -Method Post -Headers $h -ContentType 'text/plain' -Body '{"jsonrpc":"1.0","id":1,"method":"getnewaddress","params":["funding"]}').result
   ```
   (Don't name the function `R` if you wrap this in one: `R` is PowerShell's built-in
   shortcut for `Invoke-History`.)
2. On the treasury machine, send a budget to that address. Send a working amount,
   not the whole treasury.
3. After one confirmation, the pool window's **Spendable** row shows the amount, and
   the next hourly check makes the payout.

**How fast the budget is spent:** with `poolpayoutpercent=10`, each 24-hour payout
spends 10% of whatever is in the pool wallet, so a top-up of N DGB pays about N/10 on
the first day, then less each day. For a steady amount instead, set
`poolpayoutpercent=0` and `poolspendperperiod=<DGB per day>` in `pool.cfg`, then
restart the pool server. See [../README.md](../README.md) ("Two pots") and
[../../POOL-SETUP.md](../../POOL-SETUP.md) for the general setup.

## Adapting to Linux

The `Caddyfile` itself is cross-platform. On Linux, install Caddy from the
official package, place the resolved config at `/etc/caddy/Caddyfile`, put the
site under e.g. `/var/www/pool`, and use the bundled `caddy` systemd service
instead of the scheduled task. The pool exe is currently Windows-only, so the
usual setup runs Caddy and the exe on the same Windows host.
