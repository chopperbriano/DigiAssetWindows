# DigiAssetWindows — Script Cheatsheet

Every script is PowerShell. Open an **Administrator PowerShell**, `cd` to the folder, run it.
Defaults assume `C:\DigiAssetWindows` (node/pool), `C:\DigiByte` (blockchain), `C:\DigiStampPool` (Caddy/site).
Pick your role below — you only need the scripts in your section.

---

## 0. One-liners (no repo checkout needed)

Paste into an **Administrator PowerShell** — or right-click > Run with PowerShell,
they all self-elevate. Nothing to clone, nothing to unzip.

**The full DigiAsset node** — DigiByte + IPFS + the node and its dashboard. This is
the one most people want:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"
```

**Just a DigiByte Core wallet, seeded** — installs DigiByte, writes its config,
fast-syncs it from the published snapshot so it starts near the chain tip instead of
syncing for days, then **creates a wallet and offers to encrypt it** (modern
DigiByte Core does not create one on its own). No IPFS, no node, no pool:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/install-digibyte.ps1 -OutFile "$env:TEMP\install-digibyte.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\install-digibyte.ps1"
```

**Already have DigiByte Core? Seed it only** — skips the install and just downloads,
verifies, and extracts the snapshot into an existing data directory. Prompts for the
folder and sanity-checks it first (**[O]verride / [R]e-enter / [C]ancel** if it
doesn't look like a DigiByte directory):

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/snapshots/seed-digibyte.ps1 -OutFile "$env:TEMP\seed-digibyte.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\seed-digibyte.ps1"
```

**Update the DigiAsset binaries now** — latest release, SHA256-checked, clean node
shutdown, web console refreshed. Add `-IncludePool` on a pool box:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/update-binaries.ps1 -OutFile "$env:TEMP\update-binaries.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\update-binaries.ps1"
```

**Update everything incl. DigiByte Core** (pinned 9.26.7, never downgrades): re-run the
full-node line at the top of this section. It keeps your config and wallet, backs the
wallet up and stops DigiByte cleanly first.

**Health check**, latest copy saved next to the node:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node/monitor-node.ps1 -OutFile C:\DigiAssetWindows\monitor-node.ps1 -UseBasicParsing; powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\monitor-node.ps1
```

**Refresh every node helper script** into `C:\DigiAssetWindows`:

```powershell
$b='https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/node'; 'monitor-node.ps1','stop-node.ps1','update-node.ps1','update-binaries.ps1','memwatch.ps1' | % { iwr "$b/$_" -OutFile "C:\DigiAssetWindows\$_" -UseBasicParsing }
```

**Snapshot box: refresh the snapshot scripts** into `C:\snapshots`:

```powershell
New-Item -ItemType Directory -Force C:\snapshots | Out-Null; $b='https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/snapshots'; 'make-snapshot.ps1','publish-snapshot.ps1','seed-digibyte.ps1','setup-cloudflare-snapshots.ps1','snapshot-digibyte-datadir.ps1' | % { iwr "$b/$_" -OutFile "C:\snapshots\$_" -UseBasicParsing }
```

> **Seeding uses the newest published snapshot (~37 GB download, needs ~90 GB free).**
> The scripts check the space before committing to the download. Archives are
> SHA256-verified, and a failure falls back to a normal sync rather than leaving a
> half-written data directory.
>
> Back up `wallet.dat` off the machine once it is created — there is no recovery
> if the disk dies or the passphrase is lost.
>
> Handy switches for the two DigiByte scripts: `-DataDir "$env:APPDATA\DigiByte"`
> (stock DigiByte layout instead of `C:\DigiByte\Data`) and `-Force` (unattended).
> `install-digibyte.ps1` also takes `-Headless` (run `digibyted`, no GUI), `-Lean`
> (skip the optional service indexes), `-SkipSeed` (sync from genesis), and
> `-NoStartOnLogon`. Re-running is safe: an existing `digibyte.conf` is topped up,
> never overwritten, and an existing blockchain is left alone.

---

## 1. I run a NODE (host DigiAssets, earn payouts)

| Do this | Command |
|---|---|
| **Install / repair / update everything** (fast-sync is automatic on a fresh install) | `.\setup-digiasset.ps1 -PayoutAddress D_YOUR_ADDR` |
| Install with a new **Taproot** (dgb1p...) payout address made in the wallet | `.\setup-digiasset.ps1 -PayoutAddressType Taproot` |
| Install without the auto-login offer | `.\setup-digiasset.ps1 -SkipAutologon` |
| Install, answering No to "Repair asset records by itself?" | `.\setup-digiasset.ps1 -NoAutoResync` |
| Install on other ports (a second node behind the same router) | `.\setup-digiasset.ps1 -IpfsPort 4002 -DigiBytePort 12025` |
| **Check this PC** (read-only, changes nothing) | `.\setup-digiasset.ps1 -Mode Check` |
| Fix DigiByte settings and file permissions only | `.\setup-digiasset.ps1 -Mode Repair` |
| **Change the ports** on an installed node (asks for them) | `.\setup-digiasset.ps1 -Mode SetPorts` |
| Restart the node to apply edited settings (asks about DigiByte) | `.\setup-digiasset.ps1 -Mode Restart` |
| Back up the wallet to Documents\DigiByte Wallet Backup | `.\setup-digiasset.ps1 -Mode BackupWallet` |
| Uninstall the node (keeps the wallet and blockchain; asks about the rest) | `.\setup-digiasset.ps1 -Mode Uninstall` |
| **Update the binaries** to latest release | `node\update-binaries.ps1` |
| **Is it healthy?** (one look) | `node\monitor-node.ps1` |
| Watch health live | `node\monitor-node.ps1 -Watch` |
| **Stop** the node stack | `node\stop-node.ps1` |
| Stop + never auto-start again | `node\stop-node.ps1 -DisableAutostart` |
| Stop + remove everything | `node\stop-node.ps1 -Uninstall` |

> On an installed node the installer keeps these helpers directly in `C:\DigiAssetWindows`
> (e.g. `C:\DigiAssetWindows\update-binaries.ps1`). The maintenance task already updates
> DigiByte Core and the binaries every 6 h and at boot.
> `config.cfg` and `digibyte.conf` can be opened only by the account the node runs under
> and Administrators, because they hold the RPC password. Edit them in Notepad.

---

## 2. I run a POOL (the main pool, or my own)

| Do this | Command |
|---|---|
| **Build a whole pool host from scratch** | `.\setup-pool.ps1 -PayoutAddress D_YOUR_ADDR -TreasuryAddress D_POOL_ADDR -Domain pool.example.com` |
| **Put the website up** (Caddy + HTTPS + landing page) | `pool\deploy\setup-caddy.ps1 -Domain pool.example.com` |
| **Start the whole stack** (node + pool + always restart the site) | `pool\deploy\start-digistamp.ps1` |
| Restart JUST the website | `pool\deploy\start-digistamp.ps1 -WebsiteOnly` |
| **Update a running pool box** (scripts + site + binaries) | `pool\deploy\update-pool.ps1` |
| **Full stack health check** | `pool\deploy\verify-pool-stack.ps1` |
| Health check + auto-fix config | `pool\deploy\verify-pool-stack.ps1 -Fix` |
| **Website is down — why?** | `pool\deploy\diagnose-website.ps1 -Domain pool.example.com` |
| **Back up** ledger/config/wallet | `pool\deploy\backup-digistamp.ps1` |

---

## 3. I want a NEW PEER POOL that joins the network

| Do this | Command |
|---|---|
| **All-in-one: stand up a new peer pool** | `pool\deploy\provision-peer-pool.ps1 -Domain fred.example.com -PeerUrl https://pool.digistamp.co -Token SHARED_TOKEN -TreasuryAddress D_POOL_ADDR` |
| **Link an existing pool to a peer** | `pool\deploy\add-peer.ps1 -PeerUrl https://pool.digistamp.co -Token SHARED_TOKEN` |
| **Test the peer link** (both directions) | `pool\deploy\verify-peers.ps1` |
| Force one on-chain announce (spends a tiny fee) | `pool\deploy\verify-peers.ps1 -TestAnnounce` |

> `-Token` is the shared `poolpeertoken` — both pools must use the **same** value.
> Pools also auto-discover each other over the network; the token only gates trusted collaboration (ledger/payout dedup).

---

## 4. I run the SNAPSHOT box (fast-sync for everyone)

| Do this | Command |
|---|---|
| **One-time R2 setup** | `snapshots\setup-cloudflare-snapshots.ps1 -AccountId XXX -AccessKeyId XXX -SecretAccessKey XXX` |
| **Publish a fresh snapshot** (build + upload + manifest) | `snapshots\publish-snapshot.ps1` |
| **Publish archives you already built** (skips the ~45 min recompress) | `snapshots\publish-snapshot.ps1 -SkipBuild` |
| Publish ONLY the DigiByte chain (no chain.db on this box) | `snapshots\publish-snapshot.ps1 -Component digibyte` |
| Schedule it weekly (Sun 3am) | `snapshots\publish-snapshot.ps1 -Schedule` |
| Schedule it **daily** (3am) | `snapshots\publish-snapshot.ps1 -Schedule -Cadence Daily` |
| **Seed a DigiByte wallet** from the published snapshot (prompts for + validates the target folder) | `snapshots\seed-digibyte.ps1` |
| Copy a synced data dir across your own LAN | `snapshots\snapshot-digibyte-datadir.ps1 -Mode Snapshot` / `-Mode Restore` |

> `make-snapshot.ps1` is the low-level piece-builder — `publish-snapshot.ps1` calls it for you. Only run it directly to debug.
> It **builds files locally and uploads nothing**, so if you run it by hand, finish with
> `publish-snapshot.ps1 -SkipBuild` to actually publish what it made.

**Pointing someone at your snapshot?** They don't need this repo — send them the
standalone one-liners in **[§0](#0-one-liners-no-repo-checkout-needed)**:
`install-digibyte.ps1` if they have no DigiByte yet (installs *and* seeds), or
`seed-digibyte.ps1` if they already run DigiByte Core and only need the chain data.

---

## 5. Dev / troubleshooting

| Do this | Command |
|---|---|
| Update binaries, incl. pool exe | `node\update-binaries.ps1 -IncludePool` |
| Install exes you just compiled | `node\update-binaries.ps1 -FromBuild -IncludePool` |
| Force reinstall even if up to date | `node\update-binaries.ps1 -Force` |
| **Smoke-test every CLI command** (auto-discovers a real asset/address) | `node\test-cli.ps1` |
| CLI test + save transcript | `node\test-cli.ps1 -OutFile cli-test.log` |
| **Check for a memory leak** (log Private Bytes over time) | `node\memwatch.ps1 -OutCsv C:\temp\mem.csv` |
| Benchmark sync speed (prep, then run) | `node\bench-sync.ps1 -Prepare` then `node\bench-sync.ps1 -Pipeline 1` |

---

### The 5 commands you'll actually use most
```powershell
node\monitor-node.ps1                 # node OK?
node\update-binaries.ps1              # update a node
pool\deploy\start-digistamp.ps1       # (re)start a pool + site
pool\deploy\verify-pool-stack.ps1     # pool OK?
snapshots\publish-snapshot.ps1        # refresh the fast-sync snapshot
```
