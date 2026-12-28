<img src="bin/images/logo.svg" alt="DigiAsset Core logo" width="96">

# DigiAsset for Windows

> **This is a Windows port of [DigiAsset Core](https://github.com/DigiAsset-Core/DigiAsset_Core) v1.0.0 created by Matthew Cornelisse ([mctrivia](https://github.com/mctrivia)) and now maintained by chopperbriano and RenzoDD.** All core logic, chain analysis, RPC methods, and DigiAsset protocol implementation are their work. This repository only adds Windows (MSVC) build support, platform-specific stubs, and a console dashboard UI.

**One-liners:** [Install a node](#quick-install-recommended) ·
[Update & maintain a node](#update--maintain-an-existing-node) ·
[DigiByte wallet only](#install-a-digibyte-core-wallet-seeded-standalone) ·
[Seed an existing wallet](#already-have-digibyte-core-installed) ·
[Snapshot box](#snapshot-box-refresh-the-snapshot-scripts)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

## Quick install (recommended)

Host DigiAsset content and earn DGB. You do not need to clone or build anything.
On the Windows PC that will run the node, open **PowerShell as Administrator**
(click Start, type `PowerShell`, right-click **Windows PowerShell**, choose *Run as
administrator*) and paste this single line:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"
```

- It asks for your **DGB payout address**. Press ENTER and it creates one in the
  local wallet: a standard address (dgb1q...), or type T for a Taproot one (dgb1p...).
- It offers **Windows auto-login**, so the node comes back by itself after a
  reboot. Optional.
- It asks **Repair asset records by itself?** Answer Y (the default) and the
  maintenance task replaces the node's asset records (`chain.db`) from the published
  snapshot if the node ever reports it needs a resync, keeping the old file as
  `chain.db.pre-resync`. Your DigiByte wallet and blockchain are never touched.
  `-NoAutoResync` answers No.
- **Forward TCP 4001** on your router to this PC. That is how the pool verifies
  you and pays you.
- **Walk away.** It installs DigiByte Core, IPFS Desktop and the node, fast-syncs
  from the published snapshot, and keeps itself updated.
- The three apps go in **Start > DigiAsset for Windows**. On Windows 11 they are also
  pinned to the taskbar from your next sign-in. The same folder has *Node Console
  (opens in your browser)*: the live dashboard at http://localhost:8090.
- The wallet is set to open every time DigiByte starts, and a **backup is saved to
  Documents\DigiByte Wallet Backup** (it offers to copy it to a USB stick). Copy it
  off the PC.
- **Settings:** Start > DigiAsset for Windows > *Edit node settings (config.cfg)* or
  *Edit DigiByte settings (digibyte.conf)*, then *Restart node (apply settings)*.
- **Uninstall:** Settings > Apps (or Programs and Features) > **DigiAsset Node for
  Windows**. The DigiByte wallet and blockchain are always kept; it asks whether to
  keep the node's settings (pool identity + payout address) and whether to remove IPFS
  Desktop and DigiByte Core too. IPFS Desktop is installed for all users and has its
  own Settings > Apps entry, so it can also be removed on its own; the node then
  leaves it uninstalled (re-run setup to put it back - the node needs it to serve
  DigiAsset files).
- Another node behind the same router already uses 4001? Add `-IpfsPort 4002
  -DigiBytePort 12025` (any free ports) to the end of the line, and forward those instead.

Your node joins the **DigiStamp pool** (`pool.digistamp.co`) on its own. You don't
run a pool. Full walkthrough: **[NODE-SETUP.md](NODE-SETUP.md)**.

> **Thaw Day.** Use DigiByte Core **9.26.7**
> ([Windows installer](https://github.com/DigiByte-Core/digibyte/releases/download/v9.26.7/digibyte-9.26.7-win64-setup.exe),
> [all platforms](https://github.com/DigiByte-Core/digibyte/releases/tag/v9.26.7)).
> 9.26.6 is the oldest release that follows the Thaw Day rules at mainnet block
> **24,490,000** (about Nov 1 2026); on anything older the node refuses to index past
> that block. The installer and the maintenance task install 9.26.7 for you.

> **Asset safety rules.** Every node must run **win.160 or later** before mainnet block
> **24,900,000** (about Jan 11 2027), when the asset safety rules start (the same rules
> as upstream DigiAsset Core). The node dashboard's **Asset fix:** row should read
> *repaired*; see [the range-transfer overflow incident](docs/incident-2026-12-range-transfer-overflow.md).

## Update & maintain an existing node

A node already keeps itself current: its maintenance task checks every 6 hours and at
boot, updates DigiByte Core and the DigiAsset binaries, and refreshes the helper
scripts. Use these when you want something **now**. Every line downloads the
**latest** script from this repo and runs it; paste into an **Administrator
PowerShell** (they self-elevate). Each one is safe to re-run.

**Update now** — the latest release's `DigiAssetWindows.exe` + CLI (and
`DigiAssetPoolServer.exe` on a box that has it), SHA256-checked, swapped in after a
clean node shutdown, plus the web console. This is the updater to use:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/update-binaries.ps1 -OutFile "$env:TEMP\update-binaries.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-binaries.ps1"
```

The installer also leaves a copy at `C:\DigiAssetWindows\update-binaries.ps1`.

**Pool box** — the same, making sure the pool server is updated too:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/update-binaries.ps1 -OutFile "$env:TEMP\update-binaries.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-binaries.ps1" -IncludePool
```

**Repair or update everything** — DigiByte Core (to the pinned release, currently
**9.26.7**; it never downgrades a newer one), IPFS Desktop, config defaults and
start-up tasks — by re-running the installer. It keeps your config, payout address
and wallet, backs the wallet up first, and stops DigiByte cleanly before replacing it:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"
```

**Fix DigiByte settings and permissions only** — for a node installed before setup
2.39.0. Use it when `digibyte.conf` or `config.cfg` won't save in Notepad, when
DigiByte-Qt shows a "Welcome" screen and offers to download the whole blockchain, or
to get the Start-menu shortcuts and taskbar pins (they appear after you sign out and
back in). Close the DigiByte wallet first; if the Welcome screen is showing, click
**Cancel**. It changes nothing else, and the maintenance task applies the same fix
within 6 hours anyway:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode Repair
```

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

**Change the ports** — the IPFS port (default 4001, the one the pool checks) and the
DigiByte P2P port (default 12024). Change them when another node behind the same router
already uses them. The script asks for the new ports (or pass `-IpfsPort 4002
-DigiBytePort 12025`). It updates IPFS, `digibyte.conf`, `config.cfg`, the firewall and
UPnP, then restarts IPFS, DigiByte and the node. Afterwards, forward the new ports on the
router. Run it after updating the node to win.150 or later; older nodes still assume 4001.
Don't change `port=` in `digibyte.conf` by hand: the ports are also held by IPFS,
`config.cfg`, the firewall and UPnP, and this keeps them all in step.

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1" -Mode SetPorts
```

A fresh install can take the same two options, for example `... setup-digiasset.ps1" -IpfsPort 4002 -DigiBytePort 12025`.

**Health check** — DigiByte version and whether it agrees with the network, DigiAsset
sync, IPFS, the pool, port 4001, auto-start. Saves the latest copy next to the node,
then runs it (add `-Watch` to keep it refreshing):

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/monitor-node.ps1 -OutFile C:\DigiAssetWindows\monitor-node.ps1 -UseBasicParsing; powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\monitor-node.ps1
```

**Refresh all the node helper scripts** into `C:\DigiAssetWindows` (monitor, stop,
both updaters, memory watch) without running anything:

```powershell
$b='https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node'; 'monitor-node.ps1','stop-node.ps1','update-node.ps1','update-binaries.ps1','memwatch.ps1' | % { iwr "$b/$_" -OutFile "C:\DigiAssetWindows\$_" -UseBasicParsing }
```

`config.cfg` and `digibyte.conf` can be opened only by you (the account the node runs
under) and Administrators, because they hold the RPC password. Edit them in Notepad.
Edit `C:\DigiByte\digibyte.conf`: the `digibyte.conf` in `C:\DigiByte\Data` only points at it.

### Snapshot box: refresh the snapshot scripts

For the box that publishes the fast-sync snapshot. Downloads the latest snapshot
scripts into `C:\snapshots`; then run `C:\snapshots\publish-snapshot.ps1` as usual
(details in [snapshots/README.md](snapshots/README.md)). Bring DigiByte and the node
up to date on that box first, so the snapshot is built by current software:

```powershell
New-Item -ItemType Directory -Force C:\snapshots | Out-Null; $b='https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/snapshots'; 'make-snapshot.ps1','publish-snapshot.ps1','seed-digibyte.ps1','setup-cloudflare-snapshots.ps1','snapshot-digibyte-datadir.ps1' | % { iwr "$b/$_" -OutFile "C:\snapshots\$_" -UseBasicParsing }
```

## Install a DigiByte Core wallet, seeded (standalone)

Want **just DigiByte Core** — no IPFS, no DigiAsset node, no pool? This installs
DigiByte Core, writes `digibyte.conf`, seeds the blockchain from the snapshot,
opens the firewall, starts the wallet, **creates a wallet, and offers to encrypt
it**. In an **Administrator PowerShell**:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/install-digibyte.ps1 -OutFile "$env:TEMP\install-digibyte.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\install-digibyte.ps1"
```

Re-running is safe: an existing `digibyte.conf` is topped up and an existing
blockchain is left alone. Switches (`-DataDir`, `-Headless`, `-Lean`, `-SkipSeed`,
`-Force`) are listed in [CHEATSHEET.md](CHEATSHEET.md#0-one-liners-no-repo-checkout-needed).

It sets the wallet to open at every start, shows a receive address, and saves a backup
to **Documents\DigiByte Wallet Backup** (offering a USB copy). **Copy that backup off
the machine**; there is no recovery if the disk dies or you lose the passphrase.
Start > **DigiByte Wallet Tools** has *Edit DigiByte settings*, *Back up wallet* and
*Uninstall*. It is listed in Settings > Apps as **DigiByte Wallet Setup (fast-sync +
auto-start)**; uninstalling always keeps the wallet and asks about the DigiByte Core
program and the blockchain. (Install the full node on top later and the node's entry
takes over.)

### Already have DigiByte Core installed?

Then you only need the **seeding** half. This downloads, verifies and extracts the
snapshot into an existing data directory. It prompts for the folder and
sanity-checks it first. Start DigiByte Core once and close it, then in an
**Administrator PowerShell**:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/snapshots/seed-digibyte.ps1 -OutFile "$env:TEMP\seed-digibyte.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\seed-digibyte.ps1"
```

Both scripts fetch the newest published snapshot (~37 GB download, needs ~90 GB
free), check the space first, SHA256-verify every archive, and fall back to a normal
sync on any failure.

> Which one do I want? **Nothing installed yet → `install-digibyte.ps1`.**
> **DigiByte already installed → `seed-digibyte.ps1`.** **Want the full DigiAsset
> node → `setup-digiasset.ps1`**, which already does all of this for you.

## How It Works (Architecture)

Three programs work together: **DigiByte Core** (the blockchain), **IPFS Desktop**
(file storage) and **DigiAsset for Windows** (`DigiAssetWindows.exe`, the node). The
node reads the chain from DigiByte Core and pins DigiAsset files on IPFS. Its web
console is at http://localhost:8090 (keep it private, never forward it). The
components, data flow and ports are in **[ARCHITECTURE.md](ARCHITECTURE.md)**.

**Running a pool** (accepting nodes and paying hosts) is a separate job that most
people never need. See **[POOL-SETUP.md](POOL-SETUP.md)**.

## Docs

- **[NODE-SETUP.md](NODE-SETUP.md)** — run a node and get paid: install, ports, monitoring, updating.
- **[CHEATSHEET.md](CHEATSHEET.md)** — one page, every script, by role.
- **[POOL-SETUP.md](POOL-SETUP.md)** — run a Permanent Storage Pool.
- **[BUILDING.md](BUILDING.md)** — build from source (developers only).
- **[linux/README.md](linux/README.md)** — build the node and CLI on Linux, with this fork's changes.
- **[ARCHITECTURE.md](ARCHITECTURE.md)** — how the pieces fit together.
- **[CHANGELOG.md](CHANGELOG.md)** — release history.
- **[Releases](https://github.com/chopperbriano/DigiAssetWindows/releases)** — the `.exe`s and scripts for each build.

Reference: [pool/README.md](pool/README.md) (every `pool.cfg` key, verification, payouts) ·
[pool/deploy/README.md](pool/deploy/README.md) (pool deploy toolkit) ·
[snapshots/README.md](snapshots/README.md) (fast-sync snapshots) ·
[docs/asset-rules-and-burns.md](docs/asset-rules-and-burns.md) (when assets are destroyed).

## Credits

This project is a Windows port of **[DigiAsset Core](https://github.com/DigiAsset-Core/DigiAsset_Core)** created by **Matthew Cornelisse ([mctrivia](https://github.com/mctrivia))**, now maintained by chopperbriano and RenzoDD, and its contributors. The core DigiAsset protocol implementation, chain analyzer, RPC interface, database schema, and all blockchain logic are entirely their work.

Matthew Cornelisse (mctrivia) also created the original DigiAsset Permanent Storage
Pool and its protocol. This fork's pool server builds on that design so the
community can run its own paying pools, like DigiStamp.

This fork adds only:
- Windows/MSVC build system and platform stubs (WinHTTP, OpenSSL stubs, vendored SQLite3)
- Console dashboard UI (VT100-based TUI)
- Embedded web server (no separate exe)
- Sync performance optimizations (prefetch pipeline, UTXO caching)
