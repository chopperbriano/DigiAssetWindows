# Run a DigiAsset node on Windows and earn DGB

Host DigiAsset files, get paid DGB from the DigiStamp pool. The amounts are small:
this is a tip jar for helping keep DigiByte's asset data alive, not a salary (see
[Be realistic about earnings](#be-realistic-about-earnings)).

## 1. One-line install

Open **PowerShell as Administrator** (click Start, type `PowerShell`, right-click
**Windows PowerShell**, choose *Run as administrator*) and paste this single line:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"
```

It asks four things up front, then runs on its own:

1. **Your DGB payout address** — where you want to be paid. Press ENTER and it
   creates one in the local wallet. On a re-run, ENTER keeps the payout address you
   already have. A created address is standard (dgb1q...) unless you type T for
   Taproot (dgb1p...). Both are in the same wallet behind the same keys, so neither
   is safer. The pool pays either.
2. **Windows auto-login** — optional; see [below](#auto-start--running-it-unattended).
3. **Repair asset records by itself?** — press ENTER (yes) and, if the node ever
   reports that its asset records need a resync, the maintenance task replaces them
   from the published snapshot (see [Asset fix says NEEDS RESYNC](#troubleshooting)).
   Your DigiByte wallet and blockchain are never touched. `-NoAutoResync` answers no.
4. **Wallet encryption** — a passphrase needed to spend. Receiving works without one.

Then it:

- installs the **DigiByte Core GUI wallet** (9.26.7) into `C:\DigiByte` and writes its config,
- installs **IPFS Desktop** (the tray app) for all users, in Program Files, with its
  own entry in Settings > Apps,
- downloads the latest **DigiAsset for Windows** node into `C:\DigiAssetWindows` and writes its config,
- installs the **Visual C++ runtime** the node needs, if it's missing,
- **opens your local firewall** and pre-approves the apps (so you don't get scary popups),
- sets **all three to open when you log in**,
- **tests** whether you're reachable from the internet and tells you what to forward,
- drops the helper scripts into `C:\DigiAssetWindows` (`monitor-node.ps1`,
  `update-binaries.ps1`, `stop-node.ps1`, `update-node.ps1`, `memwatch.ps1`),
- installs a background **maintenance task** that, on every boot and every 6 hours,
  **updates DigiByte Core and the node** and re-checks health — logging to
  `C:\DigiAssetWindows\logs` and alerting you only if something needs your attention.
  If you said yes to question 3, it also restores the asset records (`chain.db`) from
  the snapshot when the node reports it needs a resync.

**Fast-sync is automatic.** On a fresh install it downloads, verifies and extracts
the newest published snapshot (~37 GB download, needs ~90 GB free). If there isn't
enough space, or the snapshot is unavailable, it falls back to a normal sync.
Nothing to configure.

When it finishes, it saves its summary — the router port and backup steps — to
**`DigiAsset - next steps.txt`** on your desktop.

Three apps work together. They open as normal Windows apps — a wallet window, a
tray icon, and a dashboard:

```
DigiByte Core wallet  →  DigiAsset for Windows  →  IPFS Desktop
   (GUI window)            (node + dashboard)        (tray icon)
```

> Want to run the **pool server** (accept nodes and pay hosts) rather than just
> host a node? That's a different job — see **[POOL-SETUP.md](POOL-SETUP.md)**.

### Auto-start & running it unattended

The apps open **when you log in**. Because they're desktop apps, they run while
you're **logged in**.

For an always-on node that comes back by itself after a reboot, accept when the
installer offers **auto-login**. It opens Microsoft's free
**[Sysinternals Autologon](https://learn.microsoft.com/sysinternals/downloads/autologon)**;
check it shows your account and enter your Windows password there (never into the
script). It is optional: type `N` to skip, or pass `-SkipAutologon` so it isn't
asked. Skipped it? Re-run the installer, or run Autologon yourself any time.

> Prefer to launch the apps yourself instead of at logon? Re-run the installer and
> add `-NoStartOnLogon`.

### Thaw Day

Use DigiByte Core **9.26.7**
([Windows installer](https://github.com/DigiByte-Core/digibyte/releases/download/v9.26.7/digibyte-9.26.7-win64-setup.exe),
[all platforms](https://github.com/DigiByte-Core/digibyte/releases/tag/v9.26.7)).
9.26.6 is the oldest release that follows the Thaw Day rules at mainnet block
**24,490,000** (about Nov 1 2026). The installer installs 9.26.7 and the maintenance
task upgrades older installs, so you normally do nothing. On older DigiByte the node refuses to
index past that block. If `monitor-node.ps1` shows an old DigiByte version,
re-run the installer.

## 2. Let it sync (the one wait)

With the snapshot, the node is usually caught up in **minutes to an hour**. It
takes **a day or more** only if the snapshot can't be used. Watch progress in the
**DigiByte wallet window**, or with the monitor (section 4). Leave the PC on and
logged in. Once DigiByte is synced, the node registers with the pool on its own.

> Already had DigiByte Core installed? The installer detects it and just adds the
> settings — restart DigiByte Core once if it says it wrote a new `digibyte.conf`.

## 3. Open ports on your home router (important)

Your PC's Windows firewall is opened automatically by the installer, but your
**home router** is not. To actually **host incoming connections** — and let the
pool verify you and pay you — forward these to your PC's local IP:

| Port | Protocol | Needed? | Hosts |
|---|---|---|---|
| **4001** | **TCP** | **Required** | DigiAsset / IPFS — how the pool reaches/verifies your node |
| 4001 | UDP | Recommended | DigiAsset / IPFS (QUIC — faster peer connections) |
| 12024 | TCP | Recommended | DigiByte — lets you serve DigiByte peers |

If you changed the ports (see [Changing the ports](#changing-the-ports)), forward
those instead. The monitor and the `P` key in the app show the ports in use.

**Do NOT forward 5001, 14022, or 8090** — those are local-only (IPFS API,
DigiByte RPC, and the node's web UI) and must stay private.

> How to forward a port: log into your router (usually `192.168.0.1` or
> `192.168.1.1`), find **Port Forwarding**, and send TCP 4001 to this PC's local
> IP (run `ipconfig` to find it — the "IPv4 Address").

## 4. Check that it's working — the monitor

The easiest way to see everything at a glance is the **monitor script**. From an
Administrator PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\monitor-node.ps1          # one-time status
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\monitor-node.ps1 -Watch   # live, refreshes every 15s
```

It shows one line each for **DigiByte Core** (version and sync %), **IPFS**,
**DigiAsset for Windows**, your **local firewall** + **hosting ports** (4001 and
12024), and **Pool** (are you registered?), plus a plain-English list of anything
to fix.

Other quick checks:

- **In your browser — the Node Console:** open **http://localhost:8090** (or Start >
  DigiAsset for Windows > *Node Console*). It's a
  live dashboard of your node: sync progress, DigiAssets indexed + latest
  issuances, IPFS serving, permanent-storage coverage, **DigiByte network + wallet**
  (balance, peers, verification %), and your **pool status + payout**. A second
  tab is a searchable **RPC Reference** with copy-paste examples for every method.
  The **Asset fix: range-transfer overflow** card shows whether this node's asset
  records are repaired, with the four exploited assets' totals. The same state is in
  http://localhost:8090/api/status.json as `rangeOverflowFix` (`state` is `repaired`,
  `needsResync`, `retrying`, `off` or `unknown`).
  (Loopback-only — it stays on your machine; never forward port 8090.)
- **In the app:** in the `DigiAssetWindows.exe` window press **`P`** (re-tests port
  4001) or **`N`** (lists pool nodes; yours is marked `<-- YOU`).
- **From anywhere:** visit https://pool.digistamp.co — your node shows up in the
  count once it's registered and verified.

## Keeping it updated

**It's automatic.** The maintenance task (every 6 hours and at boot) updates
DigiByte Core and the DigiAsset binaries and refreshes the helper scripts.

**Update now** — from an Administrator PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\update-binaries.ps1
```

It downloads the latest release, checks its SHA256, stops the node cleanly, swaps
the binaries and the web console in, and restarts it.

**Repair or update everything** (DigiByte Core, IPFS Desktop, config defaults,
start-up tasks): re-run the one-line install. It keeps your config, payout address
and wallet.

**Check this PC** (read-only, changes nothing): what is installed and running, whether
DigiByte, IPFS and the node agree with each other (RPC login and port), ports held by the
wrong program, and folders other accounts can change. Run it before installing on a PC
that already has DigiByte Core or IPFS, or when something seems off:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode Check
```

**Already have DigiByte Core or IPFS?** The installer uses them instead of installing
second copies: a DigiByte Core that is 9.26.7 or newer is used where it is; an existing
full blockchain and wallet (usually `%APPDATA%\DigiByte`) are used in place, with no
re-download, and its `digibyte.conf` is kept as `digibyte.conf.before-digiasset`; a
standalone kubo (not IPFS Desktop) is used as-is and never stopped by setup. A pruned
chain can't serve DigiAssets, so it is left alone and a full chain is downloaded.

**Fix settings and permissions only**: use this when `digibyte.conf` or `config.cfg`
won't save, when the DigiByte wallet shows a **Welcome** screen offering to download
the whole blockchain, or to add the Start-menu shortcuts and taskbar pins. Close the
DigiByte wallet first (click **Cancel** on the Welcome screen). It changes nothing
else:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode Repair
```

The pins show up after you sign out and back in (Windows 11). Windows Settings may
then say "Some settings are managed by your organization"; that is how Windows
labels the pin setting.

### Changing the ports

Two nodes behind one router can't both use 4001 and 12024. Update the node first
(above), then run this; it asks for the new ports:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode SetPorts
```

It updates IPFS, `digibyte.conf`, `config.cfg`, the Windows firewall and UPnP,
restarts IPFS, DigiByte and the node, and tells you what to forward on the router.
**Don't edit `port=` in `digibyte.conf` by hand** — that changes only one of the
five places the port lives.

**Memory check** (only if you suspect a leak; run once fully synced):

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\memwatch.ps1
```

It logs Private Bytes over time — leave it ~1 hr at the tip; a flat "stable"
verdict means no leak (growth *during* the initial sync is normal, just caches
filling).

## Editing the config

You normally never edit files by hand (to change ports, use
[Changing the ports](#changing-the-ports)). If you must, `config.cfg`
(`C:\DigiAssetWindows`) and `digibyte.conf` (`C:\DigiByte`) can be edited in
Notepad by the Windows user the node was installed for; other users are kept out
because the files hold the RPC password. Restart DigiByte / the node after a change.
Every `config.cfg` key is documented in [example.cfg](example.cfg), except
`rangeoverflowrepairfrom`: the block the range-transfer overflow repair re-reads from
(default 24782330; a lower height runs the repair again from there, `0` turns it off).
Leave it alone unless you are told otherwise.

## What "working" looks like

- The **DigiByte wallet** window is open and synced.
- **IPFS Desktop** is running (tray icon).
- The **DigiAsset dashboard** shows **PSP Pool: Hosting pool files** and, once the
  pool has you verified, the **Payment** row goes active.
- The dashboard's **Asset fix:** row says **repaired**.
- Port 4001 tests as **open**.

That's it — leave it running and you'll be paid from the pool for the content you host.

## Be realistic about earnings

Please don't do this to get rich — do it to help keep DigiByte's asset data
alive. A few honest points so there are no surprises:

- **The amounts are small.** This is a tip jar for hosting, not a salary.
- **You're only paid when there's DGB to pay out.** The pool pays from a shared
  treasury funded by asset-creation fees and donations. When the treasury has
  funds, they're split among all verified nodes; when it's empty, nobody is paid
  that period — the pool never pays money it doesn't have.
- **It's a share, not a fixed rate.** What you receive depends on how much is in
  the treasury and how many nodes are sharing it.
- **You must be verified** (reachable — see the port-4001 step) to be included at
  all.

You can watch the live treasury balance and every payout at https://pool.digistamp.co.

## Stopping or removing it

From an Administrator PowerShell (the installer put `stop-node.ps1` in `C:\DigiAssetWindows`):

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\stop-node.ps1                    # stop now (restarts on next boot)
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\stop-node.ps1 -DisableAutostart  # stop + don't restart on boot
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\stop-node.ps1 -Uninstall         # stop + remove boot tasks/firewall + delete C:\DigiAssetWindows
```

It shuts the wallet, IPFS Desktop, and the node down cleanly (not a hard kill).
`-Uninstall` deletes `C:\DigiAssetWindows` but leaves the DigiByte wallet (`C:\DigiByte` +
its blockchain) and IPFS Desktop installed — remove those from **Settings > Apps**
if you want them gone too.

## Troubleshooting

- **Security popups during install (UAC + firewall):** expected — approve them all.
  - **"Do you want to allow this app to make changes to your device?"** (UAC) → **Yes**.
  - **"Allow this app through the firewall?"** (DigiByte / IPFS / node) → **Allow**
    (both Private + Public). The installer pre-approves where it can, but click Allow
    if one still appears. The install can't finish without them.
- **`MSVCP140.dll was not found`:** the node needs the Visual C++ x64 runtime. The
  installer installs it automatically; if you still see this, re-run the one-liner.
- **Node closes with "IPFS Exception: Timeout":** the node needs **IPFS** and
  **DigiByte** running first. The installer waits for both and retries, so this
  should be rare — but if it happens, make sure **IPFS Desktop** (tray icon) is
  running and give it a minute; the node relaunches once IPFS is up. The node keeps
  running while DigiByte finishes syncing (it doesn't need a full sync to start).
- **Windows blue "unknown publisher" / SmartScreen box:** the apps aren't
  code-signed yet, so Windows warns on first run. Click **More info → Run anyway**.
  If your antivirus quarantines `DigiAssetWindows.exe`, allow/restore it.
- **Pool unreachable, coming and going** (the log shows "could not reach
  https://pool.digistamp.co/...", "Failed to send data", "timed out" or "Could not
  resolve host" every few minutes, while other nodes are fine): the connection from
  this PC to the internet is dropping, not the pool. The usual cause is the home
  router: it keeps track of every connection through it, and IPFS (hundreds of peers)
  plus DigiByte can fill that table, after which it drops new connections, DNS
  lookups and the pool first. The monitor's **Router / DNS** line shows it: a router
  on your network should answer in a few ms, not hundreds. To fix it:
  1. Run the repair line (Administrator PowerShell). It switches IPFS to a DHT client
     with 32-64 peers, and DigiByte to 32 connections and 5 GB a day of old blocks
     served to other nodes, then restarts them:

     ```powershell
     iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode Repair
     ```
  2. Restart the router.
  3. Use a network cable rather than Wi-Fi if you can.

  The node retries the pool within 2 minutes of a failure, so short drops no longer
  cost it its online status.
- **Payment row not active / not verified:** almost always port 4001 isn't
  forwarded on the router. Fix the forward, then press `P` in the app.
- **"DigiByte Core not responding":** the DigiByte wallet hasn't finished syncing
  yet (check with `monitor-node.ps1`), or it isn't open — open the DigiByte wallet.
- **Apps didn't come back after a reboot:** they open at **logon**, so either log
  in, or turn on auto-login (see [above](#auto-start--running-it-unattended)).
- **"Access denied" saving `config.cfg` or `digibyte.conf`, or the DigiByte wallet
  shows a "Welcome" screen:** run the **Fix settings and permissions only** line
  (see [Keeping it updated](#keeping-it-updated)). Click **Cancel** on the Welcome
  screen — don't let it start a new blockchain download.
- **PowerShell blocked / "cannot be loaded":** make sure you opened PowerShell
  **as Administrator**; the one-liner already passes `-ExecutionPolicy Bypass`.
- **Asset fix says NEEDS RESYNC:** the node's history is pruned too far back to
  re-read the blocks of the December 2026 range-transfer overflow fix, so its asset
  records still hold units the exploit created (see
  [the incident write-up](docs/incident-2026-12-range-transfer-overflow.md)). If you
  said yes to question 3 at install (the default, and what older installs have), the
  maintenance task fixes it within 6 hours: it stops the node, keeps the old records
  as `C:\DigiAssetWindows\chain.db.pre-resync`, restores `chain.db` from the published
  snapshot and starts the node again. Your DigiByte wallet and blockchain are not
  touched. It restores each snapshot at most once; if the row still says NEEDS RESYNC,
  it waits for a newer snapshot. Delete `chain.db.pre-resync` once the row says
  **repaired**. If you answered no (or installed with `-NoAutoResync`), do it by hand:
  run `stop-node.ps1`, rename `C:\DigiAssetWindows\chain.db` (for example to
  `chain.db.old`), then re-run the one-line install, which restores a missing
  `chain.db` from the snapshot.
- **A red "Maintenance:" row on the dashboard:** the maintenance script on this PC
  (setup 2.39 to 2.47) can't update itself, and the node could not update it either
  (it tries 3 minutes after it starts and then every 6 hours; the reason is in the
  log). Replace it by hand from an Administrator PowerShell, then run the maintenance
  task:

  ```powershell
  iwr https://github.com/chopperbriano/DigiAssetWindows/releases/latest/download/setup-digiasset.ps1 -OutFile C:\DigiAssetWindows\setup-digiasset.ps1 -UseBasicParsing; Start-ScheduledTask DigiStampMaintenance
  ```
