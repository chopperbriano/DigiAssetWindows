# Changelog — DigiAsset for Windows

## Overview

DigiAsset for Windows is a Windows port of
[DigiAsset Core](https://github.com/DigiAsset-Core/DigiAsset_Core) by
[mctrivia](https://github.com/mctrivia) and contributors.
All core logic, chain analysis, RPC methods, and DigiAsset protocol
implementation are their work. This port adds only Windows build support,
platform stubs, a console dashboard, and sync optimizations.

Built with MSVC 2022 (x64). The original codebase assumed Linux system
libraries (libcurl, OpenSSL, libjsonrpccpp, SQLite3). This port replaces each
dependency with either a Windows-native implementation or a locally-vendored
source copy, so the project builds and runs without any external `vcpkg` or
system packages beyond a standard Visual Studio 2022 installation plus the
Boost NuGet package.

Version format: `{upstream_version}-win.{build}` (e.g. `1.0.0-win.165`). Up to win.164 the upstream part was 0.3.3.

---

## 1.0.0-win.167 — a bare multisig sender read the same way on every node

- **Same issuer on pruned and full-history nodes.** When the coin an issuance spends is a bare multisig, a node
  keeping non-asset history has it stored under its first public key, while a pruned node asked DigiByte Core and,
  since win.166, recorded no issuer. Both now use the first key, which is what full-history nodes already hold.
  Matches DigiAsset Core.
- A new test reads incomplete and unreadable multisig scripts (DigiAsset for Windows already guarded these).

## 1.0.0-win.166 — transactions that stopped a node for good

- **Four transaction shapes no longer stall the indexer.** Each made the chain analyzer throw on the same
  block at every retry, so the node stopped syncing for good: an issuance that left change after sending to its
  last output; an issuance, exchange rate or KYC record whose input spends an output with no address; a coinbase
  read as an issuance, exchange rate or KYC record; and outputs past 65,535 (now numbered with 32 bits instead of
  being filed under the wrong output). Reported privately by JohnnyLawDGB.
- **Windows only:** with `storenonassetutxo=1`, spending an output with no address no longer throws, and
  DigiDollar output numbers are 32-bit as well.
- 13 new unit tests (`StallingTransactionTest.cpp`) against a fake DigiByte Core, below and above the safety-rules
  height, pruned and not.

## 1.0.0-win.165 — version 1.0.0 to match DigiAsset Core; the DigiAsset Core logo (setup 2.51.4)

- **Version 1.0.0.** DigiAsset Core upstream is now v1.0.0, so DigiAsset for Windows follows: this release is
  `1.0.0-win.165` (tag `v1.0.0-win.165`), not `0.3.3-win.165`. The `win.<N>` build number carries on.
  Nodes take it as an update as usual: setup compares the upstream version first, so 1.0.0 is newer than 0.3.3.
  The readme, release docs, RPC reference pages and code comments show the new version.
- **The DigiAsset Core logo on Windows.** `DigiAssetWindows.exe`, `DigiAssetWindows-cli.exe` and
  `DigiAssetPoolServer.exe` now carry the upstream logo (`docs/images/logo.svg`) as their icon, in sizes from
  16 to 256 px. It shows in Explorer, on the taskbar pin, in Task Manager and on the console window, where
  there used to be the plain Windows console icon. The web Node Console shows the logo in its official colours
  and uses it as the browser-tab icon.
- **A Node Console entry in the Start menu (setup 2.51.3; this release ships 2.51.4).** Start > DigiAsset for
  Windows > *Node Console (opens in your browser)* opens the local dashboard and RPC reference at the `webport` in config.cfg.

## 0.3.3-win.164 — a chain reorganisation is noticed after a restart; installs on PCs with Intel's ipfsvc (setup 2.51.2)

- **Install no longer stops on PCs with Intel's "ipfsvc" service (setup 2.51.2).** Setup took any Windows service
  whose name contained "ipfs" for an IPFS node already on the PC, skipped IPFS Desktop, and then stopped with
  "the IPFS on this PC is not answering". Intel's driver package installs *Intel(R) Innovation Platform Framework
  Service* as `ipfsvc` on many recent PCs. A service now counts as IPFS only when the program it runs is kubo
  (`ipfs.exe`, also behind NSSM), or it is named ipfs/kubo as a whole word. A real kubo service that is merely
  stopped is started before setup gives up, and the error names the service. The one-line installer fetches setup
  from master, so new installs had the fix at once; nodes get 2.51.2 with this release.

- **A chain reorganisation is noticed after a restart or a sync error.** The node compares its own record of its
  newest block with DigiByte Core's to see that the chain was reorganised. After a restart or an error it took both from
  DigiByte Core, so they always matched. If two or more blocks had been replaced meanwhile, what the replaced blocks
  below the newest one had recorded stayed in the database. It now uses its own record, as DigiAsset Core does
  (PR #36). This does not correct records an earlier version already left behind.
- Tests: `ReorgRecoveryTest` covers a reorganisation while the node was stopped and during an error, and that no
  block is skipped after an error. `tests/FakeDigiByteCore.h` is brought up to date with DigiAsset Core's.

## 0.3.3-win.163 — asset amounts are never rounded

- **An asset amount given as a number is never rounded.** `sendasset`, `sendmanyassets`, `burnasset`, `issueasset`
  and `reissueasset` rounded a JSON number to the asset's decimals, so `1.5` of an asset with no decimals sent 2.
  A number that is not an exact count of units, or that needs more than 15 digits, is now refused, and the error
  suggests sending it as a string. Strings were always exact, and the desktop app sends strings. Same fix as
  DigiAsset Core (PR #30).
- Tests from DigiAsset Core (PR #30): `RangeOverflowReplayTest` replays the four mainnet range-overflow
  transactions from RPC reply through the decoder into the database, then runs the one-time repair against them (what
  it removes, that it runs once, that it retries after a failure, that it leaves a pruned node alone), using a small
  fake DigiByte Core (`tests/FakeDigiByteCore.h`). `AssetSafetyRulesTest` adds royalty arithmetic below and at block
  24,900,000 and issuance rules that point outside the transaction; `MalformedChainDataTest` adds unreadable
  OP_RETURNs in each decoder.
- An empty binary value read from the database (SQLite hands it back as a null pointer) was copied with `memcpy`
  from null, which is undefined even for 0 bytes. Never seen to misbehave; found by the Linux sanitizer build running
  the new tests. `Blob` now copies only when there is something to copy.

## 0.3.3-win.162 — the node keeps the maintenance script current itself (setup 2.51.1)

- **Nodes stuck on an old maintenance script get unstuck automatically.** setup 2.39.0 to 2.47.0 (installed before
  win.157) assigned `$tmp = Join-Path $Tmp ...`; PowerShell names ignore case, so that overwrote the temp-folder
  variable and every self-update looked for `tmp\setup-latest.ps1\SHA256SUMS` and failed. Those nodes kept updating
  the exe but stayed on their old setup for good, so the win.161 automatic repair of asset records never reached
  them. (setup 2.50.0 fixed the bug, but a stuck node could not download the fix.)
- **The node now updates `setup-digiasset.ps1` itself** (`src/ScriptSelfUpdate.cpp`, Windows only): a few minutes
  after start and then every 6 hours it downloads the latest release's `SHA256SUMS` and `SHA256SUMS.sig`, checks
  the signature with the release key (RSA-SHA256 through Windows CNG, the same check the scripts make), downloads
  `setup-digiasset.ps1` from that same release, checks its hash, and replaces the installed copy only when the
  release's is a **newer** version (never a downgrade; a newer canary copy stays). The maintenance task's next run
  uses it. Program updates reached even the stuck nodes, so this reaches them too, and the script can never lock
  itself out of updates again.
- **The dashboard says so when it can't:** a red "Maintenance:" row appears only when the installed script is one of
  the stuck versions and the node could not update it either (no internet, GitHub unreachable...). Details in the log.
- `tools/release-key.ps1 -CheckKeys` now also checks the node's copy of the release public key, so a key change can
  never leave the node trusting a different key than the scripts.
- **The "Asset fix" dashboard row no longer wraps.** The NEEDS RESYNC sentence was wider than the console and
  overwrote the next row; the dashboard shows a short text now (the web console and status.json keep the full one).
- **setup 2.51.1:** the "Repair asset records by itself?" question is asked with the other install questions,
  before any download (in 2.51.0 it came near the end, although the installer promises nothing interrupts after the
  first questions). The comments in `example.cfg` and in the `config.cfg` setup writes no longer claim `rpcallow*=1`
  allows everything: since win.160 the coin-picking wallet commands, like Core's key and node-control commands,
  each need their own `rpcallow<method>=1` line.
- **Docs brought up to date:** the front page, node and pool setup guides, cheat sheet, contributing and release
  notes, snapshot and pool READMEs and the architecture notes (the new install question, the Asset fix and
  Maintenance dashboard rows, `rangeOverflowFix` in status.json, `rangeoverflowrepairfrom`, every node on win.160+
  before block 24,900,000, upstream now maintained by chopperbriano and RenzoDD, and a number of stale facts).
- Tests: `ScriptSelfUpdateTest` (a real release's signature is accepted and a tampered one refused, versions compare
  as numbers, checksum lines), `RangeOverflowStatus.DashboardTextFitsTheRow`.

## 0.3.3-win.161 — every node shows whether its asset records are repaired; pruned nodes repair themselves (setup 2.51.0)

- **The node shows its range-transfer overflow repair status** (win.159): a new **Asset fix** line on the console
  dashboard ("repaired" in green, "NEEDS RESYNC" in red), an "Asset fix" card in the web console with the four
  exploited assets' current totals and holders, and `rangeOverflowFix` in `/api/status.json`
  (`state`: `repaired` / `needsResync` / `retrying` / `off` / `unknown`). `ChainAnalyzer` records the state when
  the repair step runs; `src/RangeOverflowStatus.cpp` serves all three, so they can't disagree. Totals are counted
  exactly even past 2^64 (an unrepaired node holds more than that), recounted at most every 5 minutes.
- **Maintenance restores the asset records of a pruned node by itself** (setup 2.51.0,
  `Repair-AssetRecordsFromSnapshot`). When `/api/status.json` says `needsResync`, it pauses the supervisor, stops
  the node, moves `chain.db` aside as `chain.db.pre-resync`, and restores `chain.db` from the published snapshot
  (checksum-verified, same code as a fresh install's fast-sync). The DigiByte wallet and blockchain are not touched.
  A failed download puts the old `chain.db` back and tries again next run. Each snapshot is restored at most once:
  if the node still needs a resync afterwards, it waits for a newer snapshot instead of looping.
- **Asked on screen at install:** "Repair asset records by itself? (Y/n)". `-NoAutoResync` pre-answers No.
  Existing installs, which never saw the question, have it on.
- Tests: `RangeOverflowStatusTest` (exact totals past 2^64, the state names maintenance relies on).

## 0.3.3-win.160 — the same asset rules as DigiAsset Core (block 24,900,000), safer wallet commands

**DigiAssetWindows and DigiAsset Core now decode every asset transaction the same way, now and from block
24,900,000.** Every node needs this before that block (about 11 January 2027): a node without it can disagree with
the rest about transactions the new rules treat differently.

- **Asset safety rules from block 24,900,000** (`DigiAssetConstants::ASSET_SAFETY_RULES_HEIGHT`), identical to
  DigiAsset Core's `development` (security advisory GHSA-4j46-hmc6-g4qf, merged there on 24 Dec 2026 as `355b8c8`):
  a transfer whose instruction data is cut short is invalid (it used to skip the asset rules), and royalty arithmetic
  can't wrap (a rate that rounds to 0 no longer makes the royalty impossible to pay). Below that block nothing
  changes. The range-transfer rule from win.159 still applies at every height.
- **Adding units to an output works exactly as in DigiAsset Core again.** win.159 refused, or kept as a separate
  entry, a sum of one asset on one output that would pass 2^64; DigiAsset Core adds it as before. Every node has to
  agree, so this version does what DigiAsset Core does. It changes no balance: a scan of the whole chain on
  24 Dec 2026 found that every issuance ever made adds up to 0.24% of 2^64, so no output has ever been near it, and
  that case can only lose units, never create them.
- **Wallet commands that choose coins themselves are no longer covered by `rpcallow*=1`:** `fundrawtransaction`,
  `walletcreatefundedpsbt`, `bumpfee`, `psbtbumpfee`, `sendall`, and `lockunspent` (which could unlock coins a
  protected send had just locked). They could spend a coin carrying assets as plain DGB and destroy the assets.
  A program that needs one through the node's RPC port now needs its own line, e.g. `rpcallowfundrawtransaction=1`.
  The pool and the node's own wallet code talk to DigiByte Core directly and are not affected.
- **A send that went through is reported as sent** even if unlocking the protected coins afterwards fails (logged as
  a WARNING; restarting DigiByte Core frees them). Before, the caller was told it failed and might send again.
- Same as DigiAsset Core's advisory part 2. Tests: `AssetSafetyRulesTest`, `RpcCoreAdminBlockTest`; 200 unit tests pass.

## 0.3.3-win.159 — range transfers can no longer create asset units (security fix, 24 Dec 2026)

**Update every node.** Nodes that keep their history repair themselves on the first start (about a minute).
Pruned nodes (the default) log a CRITICAL "resync" message and need a full resync or a fresh snapshot.
The whole story, in plain words: [docs/incident-2026-12-range-transfer-overflow.md](docs/incident-2026-12-range-transfer-overflow.md).

- **What was wrong.** `DigiByteTransaction::decodeAssetTransfer` took `(lastOutput + 1) × amount` units from the
  inputs of a range transfer and credited every output with `amount`, in 64-bit arithmetic that wrapped silently.
  On mainnet a range transfer of 17,979,282,722,913,793 units to 1,026 outputs took (1026 × amount) mod 2^64 = **2**
  units and credited each of the 1,026 outputs with 17,979,282,722,913,793: units of *locked* assets created from
  nothing (`La6ChqjmkfymGbEGoga85Gfb3Rwh62RE14rLbr`, `La5hRP2jBxTyjTSj1FBVWKwGS6VH5JWR22tGDb`,
  `La3cy4DFrf4q6WiPrDRU4zpj6YWTjy1hiuLtSt`, `La5sxpCsyJx6CiJfq4F3ioGZDtSMHNF4BofNQN`, one per transaction; four such
  transactions, the first `3b57f6bd430be307a6ceec5f20b4ea23ab5ef7e7f657c232a35b63c674372214` at block 24,782,330;
  a scan of the whole chain found none earlier). Hundreds of addresses
  now show those counts. Found by DigiStamp's daily audit when imports of these units reached its marketplace.
- **The fix.** New `src/SafeMath.h`. A transfer total that does not fit in 64 bits is an invalid transfer and is
  handled like every other invalid transfer (nothing credited, the inputs go to change). Adding several
  instructions' units to one output, or change, cannot wrap either (change never throws out of the decoder). The
  percent-mode share keeps its original formula: a wrapped share is always smaller than its input, so it cannot
  create units, and changing it would rewrite history every node already agrees on. Every transfer that never
  overflowed decodes exactly as before.
- **Repairing a node's records.** On the first start after upgrading, `ChainAnalyzer::phaseRangeOverflowRepair`
  rewinds to just below `DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT` (24,782,330) and re-reads those blocks
  with the fix, once (marker `rangeOverflowRepairFrom`; `rangeoverflowrepairfrom=<height>` in config.cfg moves it
  lower and runs it again, `0` turns it off). **A node whose UTXO, vote or exchange-rate history is pruned above that
  height (the default `pruneage`) cannot rewind that far**: it logs a CRITICAL message every start and keeps running;
  correct it with a full resync, or by restoring a snapshot made with this version. A rewind that fails is rolled
  back and retried on the next start instead of being marked done (the DigiDollar backfill had the same gap).
- **Tests.** `tests/RangeTransferOverflowTest.cpp` (Unit_Tests_run, needs nothing running): the on-chain amount
  bytes `ff e0 0f f8 03 fe 01` decode to 17,979,282,722,913,793; the old arithmetic wrapped to 2; those totals are
  now refused; ordinary totals are unchanged.
- **Tested on a real node.** The snapshot box (synced, unpruned) re-read blocks 24,782,330 to 24,792,792 in 31
  seconds. Before and after, every asset's total holdings were measured over RPC: the four assets above went back to
  what really exists (for example `La5sxp…`: 18,446,744,073,709,551,618 = 1,026 × the sprayed amount, back to
  17,979,282,722,913,793), none of the 3,059 sprayed outputs still unspent holds units, and none of the other 5,975
  assets changed. A range transfer never changes an asset's total, so that comparison is exact.
- **Also:** saving a database flag for the first time no longer logs "no more rows available" (harmless, but it
  appeared next to the repair message).
- **Upstream.** The same code is in DigiAsset Core (mctrivia). Reported privately in security advisory
  GHSA-4j46-hmc6-g4qf; the fix is merged into DigiAsset Core's `development` branch with Matthew's agreement.

## win.159 — pool watchdog starts the whole stack (pool-autostart 1.1.0, stop-node 1.6.0)

- **A pool box set up without `setup-digiasset.ps1` came back only partly after a
  reboot.** That kind of box has no `DigiStampWallet` / `DigiStampNode` tasks, so
  nothing started DigiByte, IPFS or the node. The watchdog waited for DigiByte forever
  and the pool stayed down until someone started the apps by hand. On the live pool
  box that took 90 minutes after the 2026-12-11 reboot.
- **The watchdog now starts them itself on such a box**, in order: DigiByte, IPFS
  Desktop, the node once both answer, then the pool server. It starts any of them again
  if it exits, and backs off after repeated crashes. Install records how DigiByte and
  IPFS Desktop are running (program and arguments) in `pool-autostart.json`, and
  `-Mode Status` shows what the watchdog will start.
- **`stop-node.ps1` leaves `stack.stopped`** on a box with the pool watchdog, so the
  watchdog doesn't undo a stop. The file holds until the next reboot, or until it is
  deleted. `-DisableAutostart` also removes the watchdog task.
- **Corrected advice.** For a missing node start-up task, pool-autostart said to run
  `setup-digiasset.ps1 -Mode Repair`, which does not recreate start-up tasks. It now
  points at the maintenance task, which does.

## 0.3.3-win.158 — payout balance fix, RPC deadlines on Linux (setup 2.50.0)

Replaces the win.157 pre-release, which was never promoted. Includes everything in
win.157 below.

- **Dashboard payout balance.** It was fetched from the explorer over http, which now
  redirects to https. With win.157 no longer following redirects, the redirect page
  itself (Cloudflare HTML) was printed across the top of the dashboard. The balance is
  fetched over https, and only a plain number is ever shown: anything else reads
  "unavailable" and is retried in 10 minutes, instead of being printed raw. The
  open-port checks use https too.
- **RPC request deadlines also hold on Linux.** They relied on socket timeouts that
  asio ignores on Linux, so an idle client could still hold a worker there. The server
  now waits for data itself with the time left. Windows behaved correctly before.

## 0.3.3-win.157 — security review: crash and stall fixes, wallet safety, resource limits (setup 2.50.0)

Pre-release only (superseded by win.158). Also includes every change listed below it,
down to win.156.

**Check before updating:**
- The node's RPC now listens on `rpcassetbind` (default `127.0.0.1`), not on
  `rpcbind`, which is DigiByte Core's setting. If another machine reaches your node's
  RPC, set `rpcassetbind` to the address it should listen on.
- `rpcallow*=1` no longer forwards DigiByte Core commands that give away keys, touch
  files or control the node (`dumpprivkey`, `dumpwallet`, `backupwallet`, `import*`,
  `walletpassphrase`, `loadwallet`, `stop`, `setban`, ...). Allow one by its own
  `rpcallow<command>=1` line if you really need it.
- Pool box: re-run `pool\deploy\setup-caddy.ps1` to apply the new Caddyfile.

**Chain data.** No balance changes: every case below used to stall or crash the node
at that block, so no node ever recorded a different result.
- A too-short or reserved-opcode asset header is not an asset. Before, the analyzer
  hit an uncaught error and retried that block forever.
- An issuance with a truncated transfer section, and short KYC and exchange-rate
  headers, get the same guard.
- A royalty pointing at an output with no address, or an input with neither scriptSig
  nor witness, is an invalid issuance instead of a crash on every restart.

**Wallet.**
- `send`, `sendtoaddress` and `sendmany` lock every asset-bearing or unconfirmed
  wallet coin first, so DigiByte Core can't spend assets as plain DGB and destroy them.
- Only one wallet spend runs at a time. Two at once could pay one's fee with the
  other's asset coins.
- `reissueasset` only spends an issuer coin known to hold no assets.

**Node.**
- `getrandom` with "out of 0" is refused instead of ending the process.
- RPC: a whole request must arrive within 10 s (headers) / 60 s (body), with at most
  64 open connections, so a few slow clients can no longer stop it answering.
- `algostats`, `addressstats` and `digidollarstats` take whole-hour time frames only
  (up to a year).
- IPFS errors are treated as refusals: a refused pin is not cached as pinned, and
  kubo's error text is never taken for an asset's metadata or saved as a download.
- Downloads no longer follow redirects. "Could not connect" errors no longer show
  DigiByte Core's RPC password.
- Web console: only regular files are served (`/CON` used to hang it), and recent
  assets are shown as plain text.
- Fixed a small SQLite memory leak during fast sync, and `unpinPermanent`'s query.

**Pool server.**
- A "pool" found by discovery that answers with deeply nested JSON no longer crashes
  the pool. Replies from other pools are size-capped, and every discovery and
  peer-sync cycle logs errors instead of stopping.
- Caddy buffers request bodies, so slow uploads can't tie up the pool's workers.
- A forced announce runs at most once an hour (each one costs a treasury fee).
- Pool URLs with a numeric host must use a normal dotted address (`127.1`,
  `0x7f.0.0.1` and `0177.0.0.1` are refused).

## win.157 — the node and CLI also build on Linux

- **New `linux/CMakeLists.txt`, a separate Linux build.** It compiles the same `src/`,
  `cli/` and `tests/` sources with gcc against the distribution's libcurl, SQLite,
  jsoncpp and Boost. The Windows build files are unchanged, so the Windows `.exe`s are
  built exactly as before. Guide: [linux/README.md](linux/README.md).
- **CI builds it on Ubuntu 24.04** (`linux-build.yml`): node + CLI, all 134 unit tests,
  a check that the CLI reports an offline node through real libcurl, and a check that
  both builds generate the same RPC method list.
- Not on Linux yet: the pool server, and the dashboard's single-key commands.

## win.157 — pool comes back by itself after a reboot (pool-autostart 1.0.0, setup-pool 1.3.0)

- **New `pool/deploy/pool-autostart.ps1`.** It checks Windows auto-login, offering to
  open Sysinternals Autologon, and checks the node's and website's start-up tasks. It
  then installs a `DigiStampPool` watchdog that, after every sign-in, starts DigiByte,
  IPFS, the node, the pool server and the website in order. It keeps the pool server
  and the website running, checking every 30 s. `-Mode Status` shows boot time against
  sign-in time and what is up.
- **Fixes a 4-hour outage after a reboot.** The old `DigiStampPool` task ran
  `start-digistamp.ps1`, which gave DigiByte 5 minutes to answer and then quit without
  starting the pool. The watchdog waits for DigiByte for as long as it takes.
- `setup-pool.ps1` installs the watchdog instead of the old task. `update-pool.ps1`
  keeps it current, and says so when a pool does not have it yet.

## win.157 — IPFS Desktop in Settings > Apps (setup 2.50.0)

- **IPFS Desktop is installed for all users** (Program Files, `/allusers`), so it has
  its own entry in Settings > Apps / Programs and Features and can be removed on its
  own. The per-user install used before never showed up there on the test PCs.
- **Existing nodes move over on the next setup run**: this user's per-user copy (or the
  pieces an uninstall left) is removed quietly and the all-users copy installed. The
  IPFS data in `.ipfs` is not touched.
- **A removal from Settings > Apps sticks.** With no copy and no entry left, the logon
  task and the maintenance run log a warning instead of reinstalling it. A copy that
  broke but still has its entry is repaired as before.
- The maintenance run (SYSTEM) now raises an all-users copy older than
  `-IpfsDesktopVersion`; the unelevated logon task never starts an all-users install
  (it would need a UAC prompt) and only installs per user when nothing is there.
- Uninstall removes both the all-users and any per-user copy. The status block shows
  an IPFS Desktop row for Settings > Apps.

## win.157 — installs like a Windows program: uninstall, settings, wallet setup (setup 2.49.0, install-digibyte 1.15.0)

- **Listed in Programs and Features, with a working Uninstall.** The full install adds
  "DigiAsset Node for Windows"; `install-digibyte.ps1` adds "DigiByte Wallet Setup
  (fast-sync + auto-start)" (replaced by the node's entry when the full node is installed
  on top). The node's uninstall removes its tasks, firewall rules, UPnP mappings,
  shortcuts, taskbar pins and files. It **always keeps the DigiByte wallet and
  blockchain**, keeps `config.cfg` (pool identity + payout address) and `chain.db` unless
  asked, and asks separately about IPFS Desktop and DigiByte Core. DigiByte Core's own
  uninstaller runs with the wallet, blockchain and settings moved out of its folder first
  (tested against an uninstaller that wipes its whole folder). Refused on the pool box.
  Existing nodes get the entry on their next maintenance run.
- **Start-menu tools.** Start > DigiAsset for Windows gains *Edit node settings
  (config.cfg)*, *Edit DigiByte settings (digibyte.conf)*, *Restart node (apply
  settings)*, *Node status*, *Back up wallet* and *Uninstall*. Start > DigiByte Wallet
  Tools (DigiByte-only installs) has the settings, backup and uninstall tools.
- **Wallet setup finished in both installers.** After the wallet is created/loaded and
  encrypted: it is checked to be in DigiByte's start-up list (`settings.json`) and put
  there if not; a backup is saved to Documents\DigiByte Wallet Backup (and offered to
  any USB drive plugged in); `install-digibyte.ps1` shows a receive address. The final
  status shows wallet, encryption, start-up, backup and the Programs and Features entry.

## win.157 — Smart App Control, seeding fix, DigiByte-only then full install (setup 2.48.3, install-digibyte 1.14.1)

- **Pool box: `setup-caddy.ps1` 1.1.0 applies a new Caddyfile to a running Caddy.** A
  re-run wrote the new Caddyfile but `Start-ScheduledTask` does nothing while Caddy is
  running, so the live pool kept an old config that did not proxy `/identity` or
  `/proof`: every node's identity proof got Caddy's empty 404 (`Pool identity check not
  accepted (HTTP 404: empty reply)`). It now runs `caddy reload` (restarting the task if
  that is refused) and checks through the local Caddy that `/identity`, `/proof` and
  `/keepalive` reach the pool server.
- **Leftovers of an uninstalled IPFS Desktop no longer count as an install.** An
  uninstall can leave `IPFS Desktop.exe` behind; setup saw the file, said "already
  installed", and the copy never opened. On the test box the exe, `resourcespp.asar`
  and kubo's `ipfs.exe` were all left, but Electron's runtime files were gone. IPFS
  Desktop now counts as installed only with all of them (`icudtl.dat`,
  `resources.pak`, `v8_context_snapshot.bin`, `ffmpeg.dll`, app.asar, ipfs.exe);
  otherwise setup installs it fresh.
- **IPFS Desktop is really started, and the log says so honestly.** Setup counted a
  copy of IPFS Desktop in any user profile as installed, but only launched the one in
  the current profile, and printed "IPFS Desktop running" either way. A state file
  left by an install that used a separate kubo also stopped it being started. Setup
  now installs a copy for the current user when the only one is in another profile,
  launches whichever copy it found, clears a stale external-IPFS setting, waits for
  the IPFS API to answer (starting the app again once if it closed while starting),
  and logs the real result.
- Download progress no longer shows "0.0/17,179,869,184.0 GB" before the size is known.
- The end-of-install wallet notes say the wallet is encrypted when it is, instead of
  offering to encrypt it; the sync messages reflect the snapshot fast-sync and how far
  DigiByte actually is.
- **A full install on top of `install-digibyte.ps1` keeps that DigiByte.** Setup only
  recognised a DigiByte that its own state file recorded, so it reinstalled DigiByte
  over the one `install-digibyte.ps1` had just set up, stopping it to do so. Setup now
  records the version found in `C:\DigiByte` and keeps it when it is not older than
  the pin. It replaces install-digibyte's `DigiByteWallet` logon task with its own
  `DigiStampWallet`, so two tasks no longer race to start DigiByte at logon.
  `install-digibyte.ps1` doesn't add its task when a node's task is already there.
- **The wallet survives a restart, and there is only one.** DigiByte reopens only the
  wallets listed in its `settings.json`, and a wallet made over RPC isn't added unless
  asked (`load_on_startup`). `install-digibyte.ps1`'s wallet was therefore not loaded
  after the next reboot, and setup then created a second, empty `digiasset` wallet
  for the payouts. Both scripts now create and load with `load_on_startup`. When no
  wallet is loaded, each opens the one already on disk (its own, the other script's,
  or the only one there) instead of creating another. With several unknown wallets
  they create nothing and say which to open.
- **A partial chain no longer blocks seeding.** If DigiByte started before the seed
  (or after a failed one), the few GB of `blocks\` it wrote meant every later run said
  "a blockchain is already present - not seeding", and the PC synced from scratch for
  days. Under 5 GB of blocks (not pruned) now counts as partial. install-digibyte asks
  to replace it with the snapshot (default Yes), and setup replaces it. `wallets\` is
  never touched, and `indexes\` is now cleared with `blocks\` and `chainstate\`, so the
  unpacked chain can be moved into place.
- **An interrupted seed doesn't start over.** A finished 35 GB download that was
  stopped during the check or the unpack is checked and reused, not deleted. A BITS
  download an earlier run left in an error or suspended state is resumed. A failed
  download can no longer count as success (`Resume-BitsTransfer` leaked a job object
  into the return value).
- **The seeding guard only acts while DigiByte's own folder is seeded.** It also ran
  while setup downloaded `chain.db`, and would have closed a synced, running DigiByte.
- **Changed `digibyte.conf` settings are applied, and a node keeps its type.** When
  setup adds settings to the conf of a DigiByte it keeps running, it restarts DigiByte
  cleanly so they take effect. The optional service indexes are only topped up on a
  conf that already has some, since adding them to a synced lean node means hours of
  index building. New lines no longer run onto the last line of a file without a
  trailing newline.
- **Reinstall over a running node.** The supervisor stays paused from replacing the
  node until it starts with its new `config.cfg`; before, it could start the new node
  on the old config while setup was still writing it. The IPFS Desktop upgrade is
  paused too.
- **Fit and finish.** install-digibyte's summary says what actually happened (running,
  still loading, or not started), where the wallets are, how to see sync progress, and
  doesn't claim a sync from scratch when the chain was already there. Wallet
  encryption no longer announces a restart that DigiByte doesn't do, or waits 30 s for
  it. A window opened to get administrator rights stays open at the end, so its
  summary or error can be read. An existing `digibyte.conf` is reported as kept (full
  or lean), not "installing a LEAN node".

- **Nothing can run DigiByte on the folder being seeded.** The pause-file fix below
  wasn't enough. A node supervisor still running from an earlier full install
  relaunched DigiByte every minute, even during the extract. It can't be paused once
  `C:\DigiAssetWindows` is gone, and the DigiByte-only installer then had nowhere to
  put the pause. Now, throughout the download and extract, both installers check
  every 10 seconds. A DigiByte running on the folder being seeded is closed, first
  with an RPC `stop`, then a window close, and forced after a minute. The log names
  the program that started it. If that was the node supervisor (`-Mode LaunchNode`),
  it is stopped too; it starts again at the next logon. A DigiByte on another data
  folder is left alone. To tell which folder a DigiByte uses, the installers read
  `-datadir`, falling back to DigiByte-Qt's saved `strDataDir` and then
  `%APPDATA%\DigiByte`. The same check runs once more just before the unpacked chain
  is moved into place, and a failed move no longer leaves the 50 GB staging folder
  behind.
- **`install-digibyte.ps1` no longer quietly syncs from scratch.** When seeding was
  wanted but didn't happen, because of disk space, the download or the checksum, it
  now asks before starting a sync from genesis that takes days. It stops by default,
  so the problem can be fixed and the one-liner run again. `-Force` runs sync as
  before.

- **Setup refreshes all five node tools again.** In `Update-NodeTools` (since setup
  2.28.0), `$tmp = Join-Path $Tmp $tool` assigned the script's `$Tmp` download folder
  itself, because PowerShell variable names ignore case. After `monitor-node.ps1`,
  every download went to `tmp\monitor-node.ps1\stop-node.ps1\...` and failed. So
  `stop-node`, `update-node`, `update-binaries` and `memwatch` were never refreshed by
  setup or by the maintenance task. Not fatal: the install carried on. The same
  `$tmp` / `$Tmp` pattern in `Get-ReleaseChecksums`, `Update-SelfScript`,
  `Install-DigiAsset` and `Get-Snapshot` is renamed to `$dlFile` too. Those functions
  each assign it once, but PowerShell scoping is dynamic: anything they call that reads
  `$Tmp` saw the file path instead.

- **Snapshot seeding no longer loses a race with DigiByte.** Installing again on a PC
  that already had a DigiAsset node left that node's supervisor (the `DigiStampNode`
  task) running. The supervisor restarts DigiByte whenever it isn't running, so during
  the hours-long snapshot download it started DigiByte. DigiByte then began a sync from
  genesis, and the snapshot was skipped or unpacked under a running DigiByte. Both
  installers now hold `supervisor.pause` for the whole seed step and refresh it so it
  doesn't go stale after 6 h. `install-digibyte.ps1` only removes a pause it created.
  Just before unpacking, the installers stop DigiByte if anything started it anyway.
  They also remove the `blocks\` and `chainstate\` it began during the download; the
  snapshot replaces them. `wallets\` is never touched.

- **Windows 11 Smart App Control no longer stops a fresh install.** It blocks every
  program that isn't code-signed, which includes DigiByte Core and the node. Setup failed
  with "An Application Control policy has blocked this file. Malicious binary reputation".
  The Defender exclusion setup adds has no effect, because Smart App Control is separate
  from the antivirus. `setup-digiasset.ps1` and `install-digibyte.ps1` now check for it
  before installing anything. They explain the problem and offer to turn it off (default
  Yes), the same switch as Windows Security > App & browser control. Then they continue.
  If the installer is still blocked, they ask again at that point and retry. If Windows
  needs a restart first, the script says so; the one-liner can be run again after it.
  Neither script ever turns the setting off without asking, and scheduled maintenance runs
  never touch it. On most Windows 11 versions Smart App Control can't be turned back on
  without reinstalling, and a script that silently disables a protection is what
  Defender's script scanner flags. `install-digibyte.ps1 -Force` counts as the answer
  Yes. Ships to nodes with the next release; the one-liners use `master` straight away.

## 0.3.3-win.156 — second review: pool identity, node stability, steadier updates (setup 2.47.0)

A second review of the pool, the node and the installer after win.155. Pool operators:
deploy this pool server **before** re-running `setup-caddy.ps1` for `/identity`.

The larger installer hardening from this review (admin-only folders for everything SYSTEM
runs, refusing rollbacks) is **parked** on the `setup-hardening` branch: it rewrote the
update path itself, and a mistake there can only be fixed node by node. It comes back later
in small steps. Setup 2.46 was on `master` for a few hours; 2.47 takes any node that picked
it up back to the normal layout.

**Pool**

- A proven node stays proven when its IP changes: the new row carries the proof. Before,
  the proof aged out with the old row after 30 days and the node could never prove again.
- The 30-day grace for nodes that have not updated yet survives an IP change too.
- Proof nonces can't be flushed: at most 20 per IP, oldest evicted, none handed out for an
  id another secret has already proven, and a nonce is only used up once kubo has given a
  verdict (a pool-side error leaves it valid).
- `/identity` obeys the same per-IP and total row limits as registration. Registrations
  naming a private or loopback address are refused unless they come from the pool box itself;
  the verifier no longer dials such addresses.
- The storage verifier rotates through every node. It used to pick the same unreachable rows
  every round, so ten of them could stop everyone else from being checked (and paid).
- A row from before secrets existed can't be claimed by whoever sends a keepalive first.
- The grace clock starts only when proof is actually required, and restarts if it is turned
  off and on again.
- Faster: peer-id lookups use an index instead of a `LIKE` scan, the payout plan is computed
  once per minute and no longer compares every row with every other, and old storage
  challenges (30 days) and long-gone node rows (180 days) are pruned.
- Wrong-secret warnings are throttled, HTTP replies carry the right reason phrase, and
  POOL-SETUP.md matches the code again.
- Requests whose `Content-Length` is the last header no longer lose their body.

**Node**

- An RPC call that needs asset metadata no longer hangs forever when the file isn't on IPFS
  or IPFS is down; it fails after its own time limit. Sixteen such calls used to lock up the
  RPC, including `shutdown`.
- Fixed a memory leak on every uncached metadata fetch, and a race that could crash the node
  when a sync job paused while another was being queued.
- Asset metadata downloads are capped at 4 MB, and every HTTP request now has a real total
  time limit, so a huge or trickling file can't eat memory or a download slot.
- Writes from other threads no longer land inside the chain analyzer's transaction, where a
  rollback could undo them.
- DigiDollar events were sent twice, and also during the initial sync; now once, at the tip.
- RPC answers are not cached while the node is catching up (they went stale for hours).
- Cache invalidation per block is one pass over the block's addresses instead of a scan of
  the whole cache per address.
- After the initial sync the database cache drops from 256 MB + 1 GB mapped to 64 MB + 256 MB.
- `getassetholders` refuses DigiByte itself (index 1) and pages with `limit`/`offset`
  (default 10000). `/api/digidollar.json` builds only its own data and is cached for 15 s.
- PSP tables are de-duplicated and indexed. `asyncstart` accepts only known method names.

**Setup and updates** (setup 2.47.0, update-binaries 2.9.0, update-node 1.4.0, stop-node 1.5.0)

- `stop-node.ps1` pauses the supervisor first, so it no longer restarts DigiByte while it is
  being stopped (and then force-kills it).
- The manual updaters and the maintenance task share the installed-version marker, so a
  hand update isn't installed a second time. `update-binaries` keeps `-Force` when it
  elevates, and refreshes the web console and scripts even when the binaries are current.
- Pre-release canaries: `update-binaries.ps1 -Tag <tag>` installs a given release, binaries
  and scripts. Release tags now compare by build number and scripts never replace
  themselves with an older version, so the maintenance task doesn't undo it.
- `update-binaries.ps1` updates itself: when the release it installs carries a newer copy
  (checked against the signed hash), it replaces itself and hands the run to the new copy.
  From 2.9.0 on, a canary never needs the updater downloaded by hand first.
- One GitHub API call per maintenance run for the latest release instead of about eight, and
  scripts that already match the signed release are not downloaded again.
- The IPFS Desktop fallback check requires Protocol Labs' signature.
- `stage-release.ps1` writes `# release <tag>` as the first line of `SHA256SUMS` (signed;
  older nodes ignore it), checks all three copies of the public key, and scans the scripts
  with Defender before signing. `docs/releasing.md`: publish as a pre-release, canary, then
  promote.

## 0.3.3-win.155 — proven node identity, signed updates, existing installs (setup 2.45.0)

The four items left open by the win.154 review.

**Nodes prove they are the IPFS node they register as** (pool + node; the pool box needs the
new `DigiAssetPoolServer.exe` and `setup-caddy.ps1` re-run so Caddy forwards `/identity`):

- A node that has not proven itself gets a one-time nonce in its keepalive reply. It signs
  the nonce with its IPFS key (kubo `key/sign`), and the pool checks the signature with its
  own kubo (`key/verify`), which reads the public key straight out of the peer id. Until
  now anyone could register a real node's IPFS id first and be paid for its storage.
- A proof beats any earlier claim, so a node that a squatter registered first takes its id
  back, and the squatter's rows stop being paid.
- With `poolrequireidentity=1` (the default) only proven nodes are paid. Nodes registered
  before the pool first asked for proof are paid for 30 more days while they update.
  `poolidentity=0` turns proofs off. Needs kubo 0.25 or newer (IPFS Desktop has it).

**Old pool secrets are replaced.** A node still on the old 8-character secret makes a new
32-character one and binds it in the same signed proof. config.cfg changes only after the
pool accepts it; until then the new secret waits in `psp<N>secretnext`, so a retry offers
the same one.

**Updates are signed** (setup 2.45.0, update-binaries 2.6.0, update-node 1.2.0):

- Every release now carries `SHA256SUMS.sig`, an RSA-3072 signature over `SHA256SUMS` by a
  release key kept only on the release PC (`tools/release-key.ps1`). Nodes install nothing
  from a release whose signature does not verify: not the exes, web.zip, the pool server,
  the node tools, or the maintenance script itself. Before, anyone who could replace files
  on a GitHub release could push code that every node ran as SYSTEM.
- Files come from one tagged release, not `releases/latest`, so the sums and the files can't
  come from two different releases.
- The maintenance script and node tools update from the signed release instead of `master`,
  so a script fix reaches nodes with the next release.
- `vc_redist` must be signed by Microsoft. A DigiByte installer with no published checksum,
  or an IPFS Desktop installer with no checksum and no code signature, is not run.

**Existing DigiByte Core and IPFS** (setup 2.45.0):

- A DigiByte Core already installed (for example in Program Files) is used if it is
  9.26.7 or newer, instead of installing a second copy.
- An existing full blockchain and wallet (usually `%APPDATA%\DigiByte`) are used in place:
  no multi-day re-download, and the wallet stays where its owner expects it. Before,
  DigiByte-Qt was pointed at a new, empty folder and the wallet seemed to have vanished.
  Its RPC login is carried over. Its `digibyte.conf` now includes ours, and the settings ours
  owns are commented out, not deleted; the original is kept as
  `digibyte.conf.before-digiasset`. An RPC port that the node itself needs (14024) is
  moved to 14022. A pruned chain is left alone.
- A running DigiByte that setup can't stop over RPC is never force-closed. Setup asks you to
  close it, and stops cleanly if nobody does.
- A standalone kubo (`ipfs.exe` or a Windows service) is used as-is. IPFS Desktop is not
  installed beside it, and setup never shuts it down or kills it.
- config.cfg's DigiByte RPC port and login now follow `digibyte.conf` (install and Repair).
  A conf with its own `rpcport` used to leave the node talking to 14022.
- **`-Mode Check`**: a read-only report. It covers what is installed and running, which
  existing installs setup would use, whether the RPC login and port agree, the kubo version,
  peers, ports held by the wrong program or open beyond this PC, and folders other accounts
  can change.

## 0.3.3-win.154 — security and performance review fixes (pool, node, setup 2.44.0)

From a security and performance review of the pool server, the node and the scripts.

**Pool server** (needs the new `DigiAssetPoolServer.exe` and a Caddy reload on the pool box):

- **Storage-check answers now reach the pool.** Caddy never forwarded `POST /proof`, so every
  remote node's answer hit the static site, got 405, and no remote node could pass a storage
  check. `/proof` is now in the Caddyfile's API routes. `update-pool.ps1` flags the missing
  route on a live box; `setup-caddy.ps1` regenerates the file.
- **One node is paid once.** Nodes register under their full address (`/ip4/<ip>/.../p2p/<id>`),
  so a router restart made a second row, and the old row kept passing on DHT provider records
  for up to a week: the same node was paid twice. Payouts and storage assignments now take
  one row per IPFS identity, keeping the node's best scores so a new IP doesn't cost it
  standing.
- **Someone else's IPFS node can't be registered for payouts.** The oldest registration of
  an IPFS id owns it (by its secret). A new registration of that id under a different
  secret is refused and never paid. A claim lapses after 30 days without a check-in, so a
  reinstall that lost its config can register again.
- **The pool's own node is matched exactly.** The self-check passed any registration that
  merely contained the pool node's id. Registrations must now be a real libp2p id or a
  multiaddr ending in one.
- **Registration limits.** A payout address must look like a DigiByte address. At most 10
  new nodes a day from one IP address, and 5,000 active rows in all. Existing nodes always
  update.
- **Slow clients can't tie up the pool.** Each request must arrive within 15 seconds in all
  (the 10-second limit was per read, so a byte every few seconds held a worker for
  minutes). Caddy now has header and body timeouts and a 64 KB body limit on the API routes.
- **`POST /peer/announce` queues instead of fetching.** It fetched the announced URL inside
  the request, holding a worker for up to 8 seconds, and accepted any URL, including the
  pool's own kubo API. Announced and gossiped URLs must now be public http(s) hosts. They are
  probed by the discovery thread, and the endpoint replies 202.
- Token and secret checks are constant-time. `pool.cfg.bak` copies made by `add-peer.ps1` and
  `provision-peer-pool.ps1` get pool.cfg's locked ACL.

**Node:**

- **No more duplicate pin jobs.** The IPFS job queue had no uniqueness rule, so every start
  queued another pin for every file on top of the ones still waiting. A slow node worked
  through the same file two or three times, each up to the pin timeout. Duplicates are
  removed at start and can't come back, and a file that's already pinned is skipped without
  asking IPFS.
- **The web console answers only `localhost`.** A web page could point its own host name at
  127.0.0.1 and read `/api/status.json` (payout address, balances) as same-origin; requests
  naming any other host are refused. The console's files are found next to the exe, not
  relative to the working folder. That could resolve to `C:\web`, which any account can
  create.
- **Lighter when idle.** At the chain tip the analyzer checks one block hash per tick
  instead of two calls (4 RPC a second became 2). The IPFS worker checks its queue once a
  second per slot after 10 idle seconds, instead of 100 queries and new threads a second.
  The asset count is cached for 30 seconds.
- **The dashboard can't stall or pile up threads.** The IPFS-announce check started a new
  thread every frame while it was due or failing; now one at a time, retrying every 30
  seconds. The payout-balance lookup ran inside the redraw (up to 5 seconds frozen); it now
  runs in the background and retries in 10 minutes if the explorer is down.
- **Pool secret.** New installs get a 32-character secret from the OS random source; the old
  8-character one came from a generator with at most 2^32 states. An existing secret is
  kept, since the pool binds it to the node. The secret is no longer written to the log.

**Setup 2.44.0:**

- **The install folders are closed to other accounts.** `C:\DigiAssetWindows` and
  `C:\DigiByte` inherited "any signed-in user can modify" from `C:\`. The maintenance task
  runs `setup-digiasset.ps1` from one and restarts `digibyted.exe` from the other, as SYSTEM,
  so any local account could get SYSTEM rights. Install, Repair and every maintenance run now
  set them to SYSTEM and Administrators full control, the node's own user Modify, and others
  read-only. A folder that isn't open to everyone is left alone.
- **Downloads go to `C:\DigiAssetWindows\tmp`,** not `%TEMP%` (`C:\Windows\Temp` under SYSTEM),
  where another account could plant the folder and swap an installer before it ran.

## 0.3.3-win.153 — the dashboard follows a new IP after a router restart

- **External IP is refreshed while the node runs.** The dashboard's External IP, the
  port-4001 self-check and the IPFS-announce check used an address looked up once at
  start-up. A router restart that brought a new IP was never noticed until the app was
  restarted. A lookup that failed at start-up (node started while the router was still
  coming back) showed `unknown` for the whole run. It is now refreshed in the background
  every 10 minutes (every minute while `unknown`), using the same three lookup services
  as the pool keepalive, and a change is logged: `External IP changed from A to B`.
- What the pool sees was already right: the keepalive looks the IP up afresh every 20
  minutes, so a new IP reached the pool without a restart.

## Scripts after win.152 — a Taproot payout address if you want one (setup 2.43.0)

- **Install asks what kind of payout address to create** when it makes one in the
  wallet: ENTER for a standard address (dgb1q..., as before) or T for Taproot (dgb1p...).
  `-PayoutAddressType Taproot` (or `Standard`) pre-answers it for an unattended install.
  Both are in the same wallet behind the same keys, so neither is safer. The pool
  accepts and pays either. An older (legacy) wallet can't make Taproot addresses; it
  gets a standard one and the log says so. An address you paste, or one already
  configured, is never changed.

## 0.3.3-win.152 — a quieter log: yellow lines that need nothing from you are gone

- **A file nobody has warns once, not every hour.** Asset metadata and images whose creator
  never published them (no provider anywhere on IPFS) time out on every retry, forever, and
  filled the log with `IPFS node did not answer "cat/..."` / `"pin/add/..."` for the same
  few files. The first timeout per file this run is still a warning and now says so; the
  repeats are DEBUG. Every timeout is still written to `ipfs-failures.log`.
- **A failed pool storage check says what came back.** It was `not passed ()` when the reply
  was empty, which says nothing about where it went wrong; it now shows the HTTP status
  (`not passed (HTTP 502: empty reply)`). A check the pool couldn't judge (it couldn't read
  its own copy) is no longer a warning.
- **An ordinary 1-2 block fork is INFO, in one line.** DigiByte's 15-second blocks across
  five algorithms make these routine. `Fork detected at block N - rewinding` plus two more
  lines is now `Fork detected at block N - rewound 1 block (a normal DigiByte chain
  reorganisation)`. A deeper rewind is still a warning.

## Scripts after win.151 — the scripts can talk to IPFS (setup 2.42.2, monitor-node 1.7.1)

- **"IPFS is not answering" while IPFS was plainly running: fixed.** kubo, the engine in
  IPFS Desktop, answers `403 Forbidden` to any POST whose User-Agent starts with
  `Mozilla` (its guard against web pages calling the API), and Windows PowerShell's
  default User-Agent does. So the scripts' IPFS checks always failed, the IPFS connection
  settings were never applied, and the IPFS `shutdown` call in a restart or in
  `stop-node.ps1` did nothing. The node itself was never affected. Every script
  that calls IPFS (setup, stop-node, monitor-node, setup-pool, start-digistamp,
  verify-pool-stack) now sends its own User-Agent.

## Scripts after win.151 — DigiByte lighter still; every mode ends with everything running (setup 2.42.0, install-digibyte 1.10.0)

- **Install, `-Mode Repair` and `-Mode SetPorts` finish with DigiByte, IPFS and the node all
  running**, and print one line saying so (or what is not, and how to open it). Before, a
  restart was handed to the start-up supervisor, which brings things back in its own time,
  and Repair didn't check at all. The supervisor is paused while the script starts things,
  so the two can't both start DigiByte.
- **DigiByte's start-up progress is shown.** It loads and checks its block index (about 25
  million blocks) before RPC answers - many minutes on an older PC or a hard disk - and the
  window used to look hung meanwhile. The script now shows DigiByte's own step ("Loading
  block index...", "Verifying blocks...", "Loading wallet...") and logs how long each took
  to setup.log, waiting up to 30 minutes.
- **DigiByte `maxconnections=32`** (was 125 in setup 2.40.0, 400 before). DigiByte always
  makes its own 10 outbound connections, so the node follows the chain just as well; only
  the slots for other nodes to connect in shrink.
- **DigiByte `maxuploadtarget=5000`** (MB a day; was unlimited). Serving old blocks to a
  peer syncing from scratch can saturate a home upload link for hours, timing out
  everything else on it. Past the cap DigiByte stops serving old blocks; new blocks and
  transactions are always relayed.
- New installs get both. `-Mode Repair` and maintenance lower nodes on 400 or 125
  connections, on unlimited upload, or with no line for either (DigiByte's own 125 /
  unlimited); other values are left alone.

## 0.3.3-win.151 — riding out a flaky home connection; lighter on the router

A node in Australia showed "Pool unreachable" every few minutes while the pool and
other nodes were fine. Its router answered pings in up to a second and DNS lookups
failed: the PC's connection was dropping, and the node made each drop worse than it
had to be.

- **A keepalive is no longer lost to a failed public-IP lookup.** Before each keepalive
  the node looks up its public IP (to report its address). That lookup caught only one
  kind of error, so when the first lookup service timed out it gave up without trying
  the other two, and the keepalive was never sent - logged as "PSP keepalive task
  exception: request timed out" or "IPFS Exception: Unknown" (that was never IPFS).
  It now tries all three, then falls back to the last address it found.
- **Pool requests ride out a short drop.** The keepalive, the permanent-page fetch and
  storage-check answers are retried 10 s and 30 s later before counting as failed, and
  after a failure the next attempt comes in 2 minutes instead of 20 (keepalive) or 10
  (permanent list). The pool counts a node online by its keepalives.
- **The log says where the problem is.** A failed pool request now adds what it means:
  a DNS failure ("Could not resolve host", previously reported as "Failed to send
  data"), or a dropped connection from this PC, pointing to "Pool unreachable" in
  NODE-SETUP.md.
- **IPFS and DigiByte keep fewer connections** (setup 2.40.0). Stock IPFS with its port
  forwarded runs as a full DHT server with hundreds of peers (this node had 254) and
  re-announces every block it holds; DigiByte was allowed 400 peers. Together they can
  fill a home router's connection table, after which it drops new connections - DNS
  and the pool first. Now:
  - IPFS: `Routing.Type` autoclient (a DHT client; it still finds and announces
    content, and the pool dials it at the address it reports), 32-64 peers, and only
    the root of each pinned file announced (`Provide.Strategy` / `Reprovider.Strategy`
    roots - the pool's coverage check looks up exactly those).
  - DigiByte: `maxconnections=125`, DigiByte's own default.

  Only defaults are changed; a value the operator set is kept. New installs get these
  from the start. `-Mode Repair` applies them and restarts IPFS and DigiByte. The
  maintenance task applies them too, and they take effect at the next restart.
- **`monitor-node.ps1` 1.7.0 checks the router**: how fast it answers a ping, and whether
  DNS works, plus a warning when IPFS has more than 150 peers.
- `Read-Conf` in the setup scripts no longer lets a `[test]` / `[regtest]` section's value
  override the mainnet one in `digibyte.conf`.

## 0.3.3-win.150 — ports you can change; apps pinned to the taskbar; DigiByte opens its own data folder however it is started

- **The IPFS and DigiByte ports can be changed** (`setup-digiasset.ps1 -Mode SetPorts`, or
  `-IpfsPort`/`-DigiBytePort` on a fresh install). Two nodes behind one router can't both use 4001
  and 12024. The new mode asks for the new ports and rewrites everything that holds them:
  - IPFS's `Addresses.Swarm`, plus `Announce`/`AppendAnnounce` if [F] set them
  - `port=` in `digibyte.conf`
  - `ipfsswarmport` / `digibyteport` in `config.cfg`
  - the firewall rules and UPnP mappings (old mappings are removed only if they point at this PC)

  It then restarts IPFS, DigiByte and the node, with the start-up supervisor paused meanwhile, and
  prints what to forward on the router. It refuses ports below 1024, ports already used by RPC, the
  IPFS API/gateway or the web console, and the same port for both.
- **The node reads those ports instead of assuming 4001 / 12024** (`ipfsswarmport`, `digibyteport`
  in `config.cfg`). The [P] port check, the [F] announce fix (which would otherwise have announced
  4001), the IPFS reachability probe and its hints all use them. When IPFS lists several addresses,
  the one sent to the pool now prefers the configured port. `monitor-node.ps1` 1.6.0 and
  `stop-node.ps1` 1.3.0 use them too. An invalid value is logged and the default used.
- **A second `DigiAssetWindows.exe` no longer starts a second node.** It says "already running",
  tries to bring the running node's window forward, and closes. The lock is now machine-wide
  (`Global\`), so a node started from a shortcut (unelevated) also sees one started by the elevated
  supervisor. A start within 5 seconds of the old node exiting waits for it instead of being
  turned away.
- **DigiByte, IPFS Desktop and the node are pinned to the taskbar** (Windows 11). They are in
  Start > DigiAsset for Windows on every Windows version. On Windows 11 they are pinned through a
  taskbar layout file set as the Start Layout policy, the only supported way to pin. That takes
  effect at the next sign-in, or at once on the newest builds. Where Windows supports
  `PinGeneration` (24H2/25H2, 23H2 with the June 2025 update), an app the user unpins stays
  unpinned; on older builds it comes back at the next sign-in. Windows 10 is skipped because there
  the same policy locks the Start menu, and so is any PC that already has a Start layout policy.
  The installer, `-Mode Repair` and every maintenance run apply this.
- **DigiByte-Qt gets `C:\DigiByte\Data` and our settings however it is started**
  (`setup-digiasset.ps1` 2.38.0, `install-digibyte.ps1` 1.8.0). Opened without `-datadir`, for
  example `digibyte-qt.exe` double-clicked or a shortcut the fixer had not reached, DigiByte-Qt used
  `%APPDATA%\DigiByte`, showed "Welcome" and offered to download the whole blockchain. Two changes:
  - `C:\DigiByte\Data\digibyte.conf` now holds only `includeconf=C:\DigiByte\digibyte.conf`.
    DigiByte reads the conf in its data folder by itself, so a launch with just `-datadir` gets
    our settings. Checked on 9.26.7: the included file's settings and RPC port take effect.
  - Every signed-in user's DigiByte-Qt data folder (`HKCU\Software\DigiByte\DigiByte-Qt\strDataDir`)
    is set to `C:\DigiByte\Data`. A launch with no arguments at all uses that folder.

  With that file in place, every launch passes `-datadir` only: the logon task, the shortcuts and
  the installer's own launches. `-conf` pointing at a file other than the data folder's own is a
  startup error in DigiByte ("digibyte.conf ... is ignored"), so existing start-up tasks that
  still pass it are rewritten. A `digibyte.conf` already in `Data` that is a full config of its
  own (a hand-built box) is left alone and logged.
- **`digibyte.conf` and `config.cfg` can be edited by the node's user.** They were limited to
  SYSTEM and Administrators. Under UAC, an administrator's Notepad and a DigiByte-Qt opened from a
  shortcut both run unelevated, so the file could not be saved, and DigiByte-Qt could not read
  it. The node's user gets Modify: the account recorded at install, whoever is signed in, and the
  installer's user. Other local accounts still cannot read the RPC password.
- **Existing nodes get both fixes from the maintenance run** (every 6 hours and at boot), or at
  once with `setup-digiasset.ps1 -Mode Repair`, which applies only these fixes.
- **Snapshot scripts pass `-conf` only when the data folder has no `digibyte.conf`**
  (`make-snapshot.ps1` 2.9.3, `snapshot-digibyte-datadir.ps1` 1.0.2). 2.9.1 always passed it, which
  stopped DigiByte from starting on a box with a conf in both places.
- **`publish-snapshot.ps1` no longer prints "NOTHING HAS BEEN UPLOADED"** in the middle of a publish
  (1.5.1). That banner from `make-snapshot.ps1` is for a manual build only.

## 0.3.3-win.149 — publicip for multi-IP boxes; IPFS drops retried; [C] clears the log files; DigiByte-Qt shortcuts

- **Installer: DigiByte-Qt shortcuts point at `C:\DigiByte\Data`** (`setup-digiasset.ps1` 2.37.0,
  `install-digibyte.ps1` 1.7.0). DigiByte's own installer makes Start-menu and desktop shortcuts
  with no arguments, so DigiByte-Qt opened from one used the stock `%APPDATA%\DigiByte`, an empty
  folder, and offered to download the whole blockchain. Every DigiByte-Qt shortcut that targets our
  install (all users' Start menus and desktops) now gets `-datadir=C:\DigiByte\Data
  -conf=C:\DigiByte\digibyte.conf`, and a `DigiByte Core` shortcut is put on the public desktop if
  none is there. This runs after every DigiByte install or upgrade (the installer recreates its
  shortcuts), at the end of setup, and on every maintenance run, so existing installs are fixed
  without re-running setup. Shortcuts for `-testnet`/`-regtest`/`-signet` or to another DigiByte
  install are left alone.
- **Snapshot scripts reopen DigiByte-Qt with its conf** (`make-snapshot.ps1` 2.9.1,
  `snapshot-digibyte-datadir.ps1` 1.0.1). After archiving they reopened DigiByte-Qt with
  `-datadir` only. On the `C:\DigiByte` layout the conf lives outside `Data`, so DigiByte came back
  with RPC off, and `make-snapshot.ps1`'s chain.db step, which waits for RPC, could not run.
- **[C] clears the log files** (node and pool dashboards; press twice within 10 seconds). The node
  empties its log file (`logpath`, default `digiasset.log`) and `ipfs-failures.log` and deletes
  their `.1` copies; the pool does the same for `pool.log`. Logging carries on into the emptied
  files, and the freed space is shown. The files were already capped (node log `logmaxmb`, default
  50 MB, `ipfs-failures.log` 20 MB, `pool.log` 50 MB, each plus one rotated copy), so this frees
  the space now rather than fixing unbounded growth. New `Log::clearLogFile` and
  `Log::clearSideFile`, with tests.
- **`publicip=` in config.cfg: the IP the node is published at.** The node took its public IP from
  api.ipify.org, which sees the address outbound traffic leaves from. On a box with several public
  IPs (or a 1:1 NAT or VPN) that is not the address ports 4001/12024 are forwarded to, and it was
  used everywhere: the dashboard's External IP, the multiaddr sent to the pool (a made-up address
  on the outbound IP, so the pool's direct dial failed and the node passed only on the DHT
  fallback), the [P] port check, and [F], which would have announced the wrong IP. With `publicip`
  set, all of those use it; the dashboard shows "(publicip)", [5] shows both addresses, and [P]
  says how to test the published IP from another network instead of testing the outbound one.
  Anything that is not an IPv4/IPv6 address is ignored with a warning. New `PublicIpTest`.
- **[F] no longer guesses on a box with several public IPs.** It was offered when an online probe
  found port 4001 open on the outbound IP, but on a shared outbound IP that port can be forwarded
  to a different machine, and [F] then announced it. With `publicip` set, the probe (which cannot
  test the published IP) is skipped and [F] announces `publicip`. Without it, if IPFS lists a public
  address other than the outbound one, [F] is withheld and the dashboard says to set `publicip` -
  also when [F] has already announced the outbound IP.
- **Downloads IPFS drops mid-request are retried, not stuck.** Restarting IPFS while the node was
  downloading logged `CRITICAL: Threaded mainFunction exception: Failed to receive data` once per
  running download (10 by default). Only a timeout was caught; any other failure escaped with the
  job still locked, so it was never retried or removed, and everything queued behind it in the
  same sync group waited until the node restarted. Such a download is now released and retried in
  60 seconds, with one WARNING (rate-limited) instead of a CRITICAL per job. Upstream has the same
  gap.

---

## 0.3.3-win.148 — approval rules count approvers on pruned nodes; installer survives Defender

- **Approval rule (binary).** An approver signs a transfer by spending one of their own coins,
  usually plain DGB. A node not storing non-asset UTXOs had no record of it, and this fork's
  `Database::getAssetUTXO` shortcut returned it with an empty address (upstream asks DigiByte
  Core). The approver went uncounted, the transfer failed "Signers", and its assets were destroyed
  here while upstream nodes moved them. The approval check now asks Core for those addresses, and
  fails the sync loudly (retrying the block) if it cannot. New tests:
  `AssetWalletRulesDb.approverSpendingPlainDgbIsCounted`,
  `AssetWalletRulesDb.approverInputWithNoStoredAddressIsNotSilentlyUncounted` (fails without the fix
  with "Signers rule failed").
- **Logged, not changed: rules that cannot be checked.** When a transfer's rules throw
  `out_of_range` - usually a royalty asset whose exchange rate is unknown at that height - the
  transfer is recorded with its outputs as sent, so the royalty goes unchecked. Upstream does the
  same; clearing the outputs alone would make this fork disagree with upstream about who holds the
  assets. It now logs a WARNING naming the transaction.
- **Installer: Windows Defender no longer kills the DigiByte install** (`setup-digiasset.ps1`
  2.36.0, `install-digibyte.ps1` 1.6.0). Defender can flag the official DigiByte 9.26.7 installer
  as potentially unwanted software and delete it on download, so setup died with "the file
  contains a virus". When DigiByte-Core publishes the installer's SHA-256 (GitHub asset digest,
  else the release's `SHA256SUMS`), the download folder is excluded from Defender, the hash is
  checked before anything runs (a mismatch aborts), the DigiByte install folder is then excluded
  too, and the download-folder exclusion is removed afterwards. With no published hash nothing is
  excluded. The checksum is now required when published (before, any error in that step - such as
  Defender deleting the file - was logged as "checksum step skipped"). If Defender still blocks it
  (Tamper Protection, a company policy, another antivirus), the message says how to allow it.

---

## 0.3.3-win.147 — automatic pool payouts from a named wallet; pool.log; on-chain discovery reads blocks

The live pool had not paid since 2026-07-26: payouts ran only when someone pressed [E], and every
pool RPC call went to DigiByte Core without naming a wallet. Update the pool server, then set
`poolrpcwallet` (required for payouts) and `poolautopayout=1` in `pool.cfg`.

- **`pool.log` (binary):** every line the pool dashboard logs, plus startup, fatal errors and the
  two messages that went only to stderr - a rejected registration (possible payout-address
  takeover) and a payout sent but not written to the ledger. The dashboard redraws over stderr
  within half a second and keeps only its last few lines, so none of this survived. Next to
  `pool.cfg` (`poollogpath`), rotated to `pool.log.1` at 50 MB.
- **The node's log file records INFO by default (binary)**, not just warnings: which wallet it
  picked, the txindex state, sync milestones. `logfile=20` in `config.cfg` goes back to warnings only.
- **Pool on-chain discovery reads blocks (binary).** The scanner started from the chain tip on its
  first run and never saved that starting point, so every 10-minute cycle began again at the new
  tip with nothing to scan: no `DGSP1` announcement was ever read. It now saves the tip on first
  run and scans forward from there.
- **Automatic payouts: `poolautopayout=1` (binary).** Payouts happened only when someone pressed
  `[E]`; the live pool last paid on 2026-07-26. The pool now makes that same payout once per
  `poolpayoutperiodhours` (the `[E]` code was split into plan and send so both run it). A due
  payout that cannot be made - no verified nodes, empty wallet, locked wallet - is retried hourly
  and logged with the reason. Off by default; with it off, a daily warning once a payout is two
  periods overdue.
- **Payouts require `poolrpcwallet` (binary).** Every pool RPC call went to Core's plain endpoint:
  with several wallets loaded the payout failed, and with one other wallet loaded it would have
  paid from that wallet. `poolrpcwallet=<name>` (quotes optional, `""` = default wallet) now
  names it for every call; without it `[E]` and automatic payouts refuse to run. Startup logs
  the wallet and its spendable balance, or CRITICAL if Core does not have it loaded.

---

## 0.3.3-win.146 — sync errors that say why; the default wallet; a log file again; DigiByte Core 9.26.7 everywhere

Mostly fixes found on live nodes: one stuck for hours on a block with "Unknown exception" (its
DigiByte txindex was being rebuilt), one whose DigiByte also had another app's wallets loaded, and
IPFS pin warnings nobody could trace. Update the nodes and the pool server; the pool now caps paid
nodes at 10 unless `poolmaxpaidnodes` says otherwise.

- **Pool page, readme, NODE-SETUP:** name 9.26.7 as the version to run, with links to its
  Windows installer and release page. The pool page's manual-setup note still said v9.26.5.
  9.26.6 stays documented as the oldest release that follows the Thaw Day rules.
- **`monitor-node.ps1` 1.5.1:** tells you to update to 9.26.7 (its thresholds are unchanged).
- **Node messages (binary):** every "upgrade DigiByte Core" message names v9.26.7
  and its download link, not only the oldest version allowed.
- **Sync errors say what DigiByte Core said (binary).** `DigiByteException` never overrode
  `what()`, so every error DigiByte Core answered with reached the log as "Unknown exception". It
  now reads "DigiByte Core error <code>: <message>". The recovery log also named the block after
  the one that failed. Found on a node whose txindex was rebuilding from scratch: it retried
  block 24,438,840 for hours with no hint why.
- **`rpcwallet=""` selects DigiByte Core's unnamed default wallet (binary).** With a second
  wallet loaded (e.g. another app's), every wallet command failed and the default wallet could not
  be chosen: an empty `rpcwallet=` reads as unset.
- **The node writes a log file again (binary).** The Windows port dropped the line that opened
  it, so `logfile=` set a level for a file that never existed. Now `digiasset.log` next to
  `config.cfg` (`logpath`), rotated to `.1` at `logmaxmb` MB (default 50).
- **`ipfs-failures.log` (binary):** one tab-separated line per failed IPFS pin, download or unpin
  (time, request, CID, time allowed, reason). The dashboard warning is limited to one a minute
  and a failed pin was otherwise dropped silently, so there was no way to tell which files keep
  failing. IPFS being down altogether and shutdown aborts are not recorded.
- **Startup checks DigiByte Core's txindex (binary).** Missing: a CRITICAL saying sync will stall
  and how to fix it. Still being rebuilt: a warning with how far it has got, instead of the node
  silently retrying one block for hours.
- **Pool: `poolmaxpaidnodes` defaults to 10 (binary).** It defaulted to 0 (no cap), which left
  dilution in place on any pool that did not set it. `poolmaxpaidnodes=0` still removes the cap.
- **Release gate:** the Log tests (now including log-file rotation) run with the unit tests.
- **`update-pool.ps1`** refreshes `pool\deploy\site` too, so a later `setup-caddy.ps1` run can't
  copy an old page back over the live one.
- **`getassetdata` reports an approval rule's required weight (binary).** It said
  `"required": false` for every asset with an approval rule: `DigiAssetRules::toJSON` wrote
  `!_signersRequired`, turning the weight into a bool. It now reports the number the approvers'
  weights must reach. Only the RPC output changes: validation (`checkRulesPass`) always used the
  real weight, so no indexed state or past verdict changes. New test:
  `DigiAssetRules.approvalToJSONReportsTheRequiredWeight` (fails on the old line, passes now).

## 0.3.3-win.145 — storage nodes paid for what they hold; a clean shutdown that answers in time

Both changes are in the binaries. Update the pool server and the nodes together, and set
`poolmaxpaidnodes` on the pool (it defaults to 0, no cap, which leaves dilution as it was).

### Storage nodes paid for what they hold, not for showing up

The pool paid every verified node a share of one pot, weighted by how much of the whole
list it seemed to hold. Every node stores everything, so each new node shrank every share,
and a node with one large video earned the same as one with a thumbnail. Release the pool
server and the node together; either works with the other's older version.

- **A capped paid set** (`poolmaxpaidnodes`, default 0 = no cap). The most reliable,
  longest-serving nodes are paid; the rest wait and keep their scores. This is what stops
  dilution.
- **Paid copies per file** (`poolreplicas`, default 3). Each file is assigned to that many
  paid nodes by rendezvous hashing, so assignments stay put when a node comes or goes.
- **Paid by bytes.** The verifier measures each file's size from the pool's IPFS, and a
  node's weight is bytes assigned x how surely it holds them x reliability.
- **Storage challenges.** The keepalive reply now carries a challenge: the SHA-256 of a
  random byte range of a file the node is assigned. The node answers from its own pinned
  copy on `POST /proof` (never fetching a file to answer) and the pool checks it against its
  own. Ignoring a challenge after answering before counts as a fail. A node on an older
  client keeps `poollegacyweight` (default 0.5) of its weight, judged by DHT coverage as
  before. `poolchallenges=0` turns challenges off.
- The rules are in `pool/StoragePlan.h`, unit-tested in `tests/StoragePlanTest.cpp`. See
  `pool/FAIRNESS.md`.
- **Pool page:** the node map uses Esri's keyless dark-gray tiles (Carto's tile server now
  answers every tile with "API KEY REQUIRED"), and the "what the pool does" list describes
  challenges and pay by bytes held.

### A clean shutdown that answers in time

A snapshot publish on 2026-10-08 failed with `libcurl error: 22` from `cli shutdown`, and the
script blamed rpcallow even though its preflight had just confirmed `shutdown` was allowed.

- **22 was a timeout, not a refusal.** The node links its own WinHTTP curl stub, whose
  `CURLcode` numbering differs from real libcurl: 22 there is `CURLE_OPERATION_TIMEDOUT`. The
  CLI's HTTP client annotated errors by real-libcurl numbers (7, 28), so a timeout was never
  labelled and a refused connection never recognised. It now compares the named constants, and
  the CLI says "the node did not answer ... in time" for a timeout and recognises "RPC service
  is down" again (its prefix test never matched).
- **The `shutdown` RPC replies at once (binary).** It stopped the chain analyzer - which
  finishes its block - and IPFS on the RPC thread before replying, which outlasted the CLI's
  10 s timeout while the node went on shutting down. It now just signals the main thread,
  which already does the full ordered teardown (RPC, web console, analyzer, pool threads,
  IPFS, WAL flush) and exits.
- **make-snapshot 2.9.0** (already on master) fails fast only on an explicit "forbidden" and
  otherwise waits the full `-StopWaitSec` for the node to exit, so it works with older nodes too.
- **Shutdown no longer waits out stuck IPFS pins (binary).** The next run then sat in "Waiting
  for the DigiAsset node to exit" past the 10-minute limit. `IPFS::stop()` aborts in-flight
  requests through the curl progress callback, but the WinHTTP stub only polled that between
  body chunks - a request still waiting for its response ignored it. An IPFS `pin/add` for
  content nobody serves waits up to 20 minutes, and a node with a backlog of those could not
  stop until each timed out. The stub now tracks in-flight requests (by id, so a reused handle
  value is never closed by mistake) and `CurlHandler::abortAllTransfers` closes them, which
  cancels the blocked WinHTTP call at once. Tested with a server that accepts and never
  answers: the request ends ~0 s after the abort (it hung until the server gave up without the
  fix), and requests work normally once the abort is lifted.

---

## 0.3.3-win.144 — punch list: installer fixes, GUI fixes, docs rework

The script and doc changes reached nodes through master; the GUI fixes are the binary change in
this release. All found in a review of the installer, the two GUIs and the
operator docs before the next snapshot republish.

### Installer (setup-digiasset 2.35.0, install-digibyte 1.5.0, seed-digibyte 1.6.0, make-snapshot 2.8.0)

- **A re-run no longer changes the payout address.** ENTER at the payout question created a
  new address every time and overwrote `config.cfg`, so each "safe re-run" moved the earnings
  address and re-registered the node with the pool. ENTER now keeps the configured address
  (shown in the prompt), and unattended re-runs reuse it too.
- **The snapshot is only downloaded when it fits.** The install stopped only below 25 GB free
  while the snapshot alone is a ~37 GB download plus its unpacked size. Each archive's
  `sizeBytes` is now checked against ~2.5x free (archive in `%TEMP%` + ~1.5x unpacked); short
  of that it syncs normally instead.
- **Snapshots unpack into a staging folder** and move into place only when `tar` succeeds. A
  failed extract used to leave a half-written `blocks\`, and a re-run then skipped the restore
  and started DigiByte on a damaged chain. (`install-digibyte.ps1` too.)
- **`tar` gets quoted paths and is Windows' own `System32\tar.exe`.** An array
  `-ArgumentList` is joined with bare spaces under PowerShell 5.1, so a profile path with a
  space split in two and the extract failed after the download; Git's GNU tar on PATH reads
  `C:\...` as a host. All four call sites (setup, install-digibyte, seed, make-snapshot).
- **Re-running on a full disk** warns instead of refusing when the blockchain is already there.
- **The closing summary is saved to the desktop** as "DigiAsset - next steps.txt" (ports with
  this PC's IP, wallet backup, payout, health check, config), and the window waits for Enter
  instead of closing after 60 s - an install with a snapshot runs for hours and people walk away.
- **Earnings wording follows the payout address**: "paid into the wallet on this PC" only when
  the address is that wallet's (`getaddressinfo` `ismine`), otherwise "paid to the address you gave".
- **Config editing**: the summary and the `config.cfg` header say to open Notepad with *Run as
  administrator* - the file is limited to Administrators, so a normal Notepad was denied.
- **Port 4001 test that could not run** now says so, instead of "NOT reachable - forward it".
- **Downloads no longer crawl under PowerShell 5.1**: `$ProgressPreference` is silent for
  `Invoke-WebRequest`; the snapshot download and extract keep their own progress bars.
- **`update-binaries.ps1` is installed** with the other helper scripts (and refreshed by the
  maintenance task), so the one recommended updater is on every node.
- A failed install says that re-running the same one-liner is safe and resumes; the script's
  own header text matches the current flow (three questions, IPFS floor, three modes).

### GUI (binary)

- **Console: the pool probe no longer runs away.** A failed `/nodes.json` probe was never
  timestamped and nothing stopped overlapping probes, so whenever the pool was unreachable
  (and briefly at every start) each ~500 ms frame started another network probe. An in-flight
  guard now allows one at a time, and a failure retries after ~30 s.
- **Console: "Checking pool..."** until the first probe answers, instead of a red "Pool unreachable" at every start.
- **Console [P] Ports** no longer tests the web console port from the internet - it listens on
  127.0.0.1 only, so it always reported "Closed" as a warning.
- **Web console: DigiDollar card** - the "Your holdings" row (always "none"; the server never
  sent it) is gone (`getwalletbalances` reports it), and a node with `trackdigidollar=0` shows
  "not tracked" instead of "indexing" forever (`ChainAnalyzer::shouldTrackDigiDollar` is now public).
- **Web console: sync %** caps at 99.99% while the node is behind, instead of rounding to 100.00%.

### Docs

- **readme.md is a landing page**: the install one-liner first with four bullets, a Thaw Day
  note, the update/maintain one-liners (one updater: `update-binaries.ps1`), and links. Build
  instructions, build options and the repo layout moved to the new **BUILDING.md**; the
  components/ports tables and the DigiByte version-floor reasoning to **ARCHITECTURE.md** §6.
  The stale manual install (hand-written `rpcpassword=pass11`), the old TOC with its dead
  `#Documentation` link, and the "Removed in win.137" note are gone. Snapshot size is stated
  without a DigiByte version or height, so it cannot go stale.
- **NODE-SETUP.md**: one-liner first; the three questions; auto-login offered by the installer;
  Thaw Day; sync time ("minutes to an hour with the snapshot") no longer contradicts itself;
  updating = automatic + `update-binaries.ps1` + re-run to repair; editing config as administrator.
- **CHEATSHEET.md** uses `update-binaries.ps1` throughout and drops the redundant `-SnapshotUrl` row.
- **docs/releasing.md** builds with `-DBUILD_TEST=ON` (the tests it runs were never built) and
  counts the assets as six plus SHA256SUMS.

---

## 0.3.3-win.143 — DigiByte Core 9.26.7; the node allows its operator tools by default; update one-liners; safer updaters

The binary change is the RPC default below. The script changes reached nodes through master
and are listed so the release notes are complete.

### DigiByte Core 9.26.7 for new installs (setup-digiasset 2.34.0, install-digibyte 1.4.0)

DigiByte Core v9.26.7 (released 2026-10-06) is a small follow-up to 9.26.6: faster chain-info
requests, no false fatal error on shutdown, wallet fixes. Block rules, oracle requirements and
the Thaw Day height (24,490,000) are unchanged, and an upgrade from 9.26.6 needs no reindex.
The installers now pin 9.26.7; existing nodes already move to it through the maintenance task,
which follows DigiByte's latest release (wallet backup and clean stop first).

- Verified: the installer's asset lookup picks `digibyte-9.26.7-win64-setup.exe` and it matches
  the release's `SHA256SUMS`.
- The one RPC change - `getblockchaininfo`'s `difficulty` now means the tip block's - does not
  touch the node, which reads difficulty only from `getblock`/`getmininginfo`.
- 9.26.6 stays the minimum in the node's Thaw Day guard and in `monitor-node.ps1`: it is the
  oldest release with the Thaw Day rules.
- IPFS Desktop: 0.50.1 is still its newest release and is what the installer pins.

### The operator-tool RPCs are allowed by default (binary)

The bundled scripts need five node RPCs: `version`, `syncstate`, `getnodestats`,
`getipfscount` and `shutdown` (sync state, and a clean `cli shutdown` instead of a force kill).
The installer writes `rpcallow` lines for them, but any config that did not come through it
refused them: one copied from `example.cfg` (`rpcallow*=false`), one written by the node's own
first-run questions, or one built by hand. That is how the snapshot box on 2026-10-03 could
not stop its node. Now:

- **The node allows those five unless the config names them** (`RPC::Server::isOperatorToolMethod`,
  checked after explicit entries and before the `rpcallow*` wildcard). `rpcallow<method>=0`
  still refuses one; everything else, wallet and send methods included, is unchanged. The RPC
  listens on loopback and needs `rpcuser`/`rpcpassword` either way.
- **`example.cfg`** lists them explicitly, with a note on why.
- **The first-run questions** write them when the operator declines "allow all RPC commands".
- Tested in `RPC_ServerTest` against `rpcallow*=0`: the tool methods are allowed, an explicit
  `rpcallowgetipfscount=0` still refuses, and `sendasset` / `getencryptedkey` stay refused.

### One-liners for updating, in the readme and cheatsheet

The readme only had install one-liners. It now opens with a jump line to every one-liner
and has an **Update & maintain an existing node** section: update the binaries now
(`update-binaries.ps1`, `-IncludePool` on a pool box), update everything including DigiByte by
re-running the installer, run the health check, refresh all node helper scripts, and refresh
the snapshot scripts on the snapshot box. Each downloads the latest script from master. The
same lines are in `CHEATSHEET.md` section 0.

### Updaters: clean stop, supervisor pause, checksums (update-binaries 2.5.0, update-node 1.1.0)

- **`update-binaries.ps1` force-killed the node** to swap its exe — the torn-`chain.db` risk
  the maintenance updater stopped taking in setup 2.28.0. It now asks `cli shutdown` and
  waits up to 2 min first. `update-node.ps1` already shut down cleanly but gave it 30 s;
  now 2 min.
- **Both hold `supervisor.pause`** during the swap. They disabled the start-up tasks, but
  disabling a task does not stop the copy running since logon — the launcher that restarts
  the node whenever it exits — so it could relaunch the old exe mid-swap.
- **`update-node.ps1` verifies SHA256SUMS** like `update-binaries.ps1` does; it only checked
  that the download looked like an exe.

### make-snapshot 2.7.0: archive chain.db first; check rpcallow before starting

A snapshot run on 2026-10-03 failed at the chain.db step after the DigiByte archive had
already taken 35 minutes, and exposed a second problem that would have stopped it anyway:

- **Archive order.** A chain.db must be at or behind the DigiByte snapshot it ships with — a
  restored node catches up through newer blocks, but cannot have analysis for blocks its
  wallet lacks. `New-Manifest` refuses the other way round, and in an unattended publish that
  refusal aborts. DigiByte was archived first and chain.db second, so the node had always
  indexed further by then (24,320,760 vs 24,320,499 in that run). It went unnoticed only while
  chain.db's height was never recorded (always 0, which skips the check) — the 2.4.1 fix made
  every unattended publish trip it. chain.db is now archived first: the node can never be
  ahead of the DigiByte it reads, so the pair always comes out in the safe direction.
- **Preflight.** If the node is running and its `config.cfg` does not allow the `shutdown` RPC,
  the run stops before anything is stopped or compressed, naming the `rpcallow<name>=1` lines
  to add. An explicit `rpcallow<name>` wins over `rpcallow*`, as in the node.
- **The failure message** for a refused shutdown names that likely cause. `libcurl error: 22`
  means the node answered with an HTTP error, which the CLI reports without the body.

### Re-running an installer on a live box (setup-digiasset 2.33.0, install-digibyte 1.3.0)

Both installers reinstalled DigiByte on every run: over a running wallet (NSIS fails on the
locked files), with no wallet backup, and down to the pin even if the maintenance task had
moved the node past it. They now keep an installed DigiByte that is equal to or newer than the
pin, and otherwise back up the wallets, stop DigiByte cleanly (up to 5 min) and — in
setup — hold the supervisor pause before installing. Setup records the version actually
installed, so the maintenance task does not reinstall a newer one.

---

## 0.3.3-win.142 — DigiByte Core 9.26.6 and the Thaw Day guard

The binary changes are the Thaw Day guard and one cleanup. The script changes (installer pins,
safe DigiByte updates, monitor) already reached nodes through master and are listed so the
release notes are complete. Everything here must be in place before mainnet block 24,490,000.

### Cleanup: the oracle price was captured twice per block

`phaseSync` called `captureOracleCommitment` twice in a row for every block — merge `0be3b9a`
kept both copies of the same change (the fork's and upstream's commit of the DigiDollar
indexer). It never changed data: an epoch guard skips blocks whose price is already recorded
and the write is `INSERT OR IGNORE`. But on a block with no commitment yet, the second call
fetched the coinbase transaction from DigiByte Core again for nothing. Now called once.

DigiByte Core v9.26.6 (released 2026-10-01) carries **Thaw Day**: new DigiDollar block rules
that activate at mainnet block **24,490,000** (around November 1, 2026). The release notes say
every full node must upgrade before that height, DigiDollar user or not, because older
software can disagree about valid blocks after it — the same failure shape as the 2026 Groestl
split. The rules cover mint price checks, vault accounting and redemption, not transaction
formats, so the node's DigiDollar decoder needs no change for it.

- **`setup-digiasset.ps1` 2.31.0 and `install-digibyte.ps1` 1.1.0** pin 9.26.6 for fresh
  installs (`-DigiByteVersion`). Existing nodes already move to it on their own: the
  maintenance task updates DigiByte to the latest release.
- **`monitor-node.ps1` 1.5.0** warns on DigiByte older than 9.26.6, with the number of blocks
  left before Thaw Day, and fails once the chain is past it. The peer-count line is now
  reported independently of the version line.
- **readme** manual-install link points at the 9.26.6 installer.

### Rolling DigiByte forward safely (setup-digiasset 2.32.0, install-digibyte 1.2.0, seed-digibyte 1.5.0, make-snapshot 2.6.0)

The maintenance task updates DigiByte to the latest release on its own, so 9.26.6 started
rolling out the day it was published. The v9.26.6 upgrade notes ask operators to back up
wallets, "stop the old node normally and wait for it to exit", and let a possibly long
start-up finish. Several scripts did not:

- **Wallets are backed up before every DigiByte update.** `backupwallet` for each loaded wallet
  into `C:\DigiByte\wallet-backups\<wallet>-before-<version>-<time>.dat` (newest 10 kept per
  wallet; an encrypted wallet's copy stays encrypted). A failed backup is logged and the update
  goes ahead, since it replaces program files, not wallet data, and skipping it could leave a
  node short of a required upgrade.
- **DigiByte gets 5 minutes to exit after RPC `stop`**, not 60 seconds, before a last-resort
  force kill, which is now logged. A big node flushing its chainstate can take minutes, and a
  hard kill can mean a long rebuild on the next start. Same for `install-digibyte.ps1`'s
  daemon-to-wallet swap, which used to kill without asking.
- **`make-snapshot.ps1`** waits up to `-StopWaitSec` (default 10 min) for DigiByte to exit,
  where it used to give up after 60 seconds.
- **`seed-digibyte.ps1`** stops DigiByte over RPC before replacing `blocks\` + `chainstate\`
  (the wallet in the same folder is not replaced, so a hard kill could damage it), and refuses
  a snapshot written by a newer DigiByte than the one installed, unless `-Force`: an older
  program may not read newer data, and once the snapshot is rebuilt on 9.26.6 a 9.26.5 wallet
  reseeding from it would be exactly that.

Not a risk here: both installers write `prune=0`, so 9.26.6's DigiDollar history retention
floor (block 23,627,520) never meets a small prune target.

### The node will not index past Thaw Day against older DigiByte (binary — next release)

A flat minimum of 9.26.6 would stop every node whose DigiByte the maintenance task has not
updated yet, weeks before it matters. So the minimum depends on the height, which is the
actual risk (`THAW_DAY_HEIGHT` = 24,490,000, matching `consensus.nDDThawDayHeight` in DigiByte
Core v9.26.6 `src/kernel/chainparams.cpp`; `THAW_DAY_NODE_VERSION` = 92606):

- **At startup**, DigiByte older than 9.26.6 is a warning with the blocks left while the chain
  is below Thaw Day, and a refusal to start once it is at or past it. 9.26.5 stays the hard
  floor below that height.
- **While running**, the chain analyzer asks DigiByte for its version the first time it reaches
  a block at or past Thaw Day (once, then remembered). If it is older than 9.26.6 it stops
  before that block's database transaction with a clear cause, and the normal recovery path
  keeps retrying with back-off - so a node that started weeks earlier on 9.26.5 pauses at
  exactly the right block and resumes by itself once DigiByte is upgraded.

Left at 9.26.5 on purpose: statements about the published snapshot (built with 9.26.5) and the
DD-address spec citations.

---

## 0.3.3-win.141 — asset sends quote the fee they pay and stop splitting coins; DigiDollar DD… addresses; the pool can remove entries; the node comes back after a reboot

Two kinds of change here. The **asset wallet fixes, DD addresses and the pool's
`/permanent/remove`** are in the binaries and arrive with this release. Everything from
*At login, all three apps…* down is in `setup-digiasset.ps1` 2.30.0 / `make-snapshot.ps1` 2.5.0
/ `monitor-node.ps1` 1.4.0, which already reached nodes through the maintenance task's
self-update from master; they are listed here so the release notes are complete.

The wallet fixes and DD addresses come from mainnet testing of upstream DigiAsset Core
`asset_features` 92dae26 (PR #26) — a phone wallet round trip of asset 5381 — and apply to this
fork unchanged.

### Pool: POST /permanent/remove

`/permanent/add` is INSERT OR IGNORE and had no inverse, so a bad entry was permanent. A
publisher sent `ipfs://<cid>` strings for a while, leaving rows no node can pin (83 on
pool.digistamp.co's frontier page). `DigiAssetPoolServer.exe` now takes, with the same token as
add, either `{"token":"…","cids":"a,b"}` (remove those, reporting `requested` and `removed`) or
`{"token":"…","malformed":"true"}` (remove every row whose cid holds a character that is not a
letter or digit — no real CID does). Details and cautions in `pool/README.md`.

Verified on a local pool server with a scratch database: wrong token 403; both or neither mode
400; the sweep removed only the `ipfs://` row and left the valid CIDs; explicit removal of one
present and one absent CID reported requested 2 / removed 1. **Before sweeping the live pool**,
the publisher must send bare CIDs, or the next publish puts the rows back — the assets site's
`publishAssetToPool` now normalises every CID itself (Assets `697a19a`), so deploy that first.

### Asset send dry runs quote the fee the send actually pays

A `sendasset` dry run quoted `estimatedMinerFee` 0.00170192 DGB; the broadcast send then paid
0.0225 DGB, about 13x more. The dry run priced the fee itself with `estimatesmartfee` (conf
target 6, over a guessed size), while the send called `fundrawtransaction` with no fee option,
so the wallet funded at its own rate — 0.1 DGB/kB on the tester's node.

The dry run now funds the transaction exactly as the send does — same coin locking (asset
and unconfirmed coins can never pay the fee), same wallet fee rate — without signing or
broadcasting it, and reports the fee the wallet chose. Funding moved into one helper
(`fundOnce` in `AssetWallet.cpp`) used by both paths, so they cannot drift apart again. Applies
to the dry runs of `sendasset`, `burnasset`, `issueasset` and `reissueasset`.

The send itself is unchanged and still pays the wallet's rate: matching the quote to the wallet
keeps the operator's fee settings in charge, rather than overriding them with a lower rate. If
the wallet cannot fund the transaction at quote time (not enough confirmed DGB), the dry run
falls back to an estimate — now at the wallet's `paytxfee` when one is set.

### A small send no longer splits a large asset coin

For a 1-unit send the wallet split a 96-unit coin although three 1-unit coins of the same asset
were in the wallet; selection was largest-first only. It now prefers, among confirmed coins
holding only that asset: one holding exactly the amount (no asset change at all), else the
smallest single coin that covers it (keeps big coins whole), and only then gathers coins
largest-first as before. Coins carrying other assets too are never chosen as a single-coin
match, since they would drag those assets into the transaction as change.

### Already fixed here, still open upstream

- The flood of `nonstandard: <txid>` lines (63,760 in one sync) for `6a bf 01…` coinbase outputs:
  this fork classifies those as DigiDollar oracle commitments and prints only with
  `DGBCORE_DEBUG_SCRIPTS` set.

### DigiDollar addresses in their DD… form

The same testing found DigiDollar outputs reported only under their taproot `dgb1p…` address,
while DigiByte wallets show them as `DD…`. The node takes addresses from DigiByte Core's
`getrawtransaction`, which knows nothing of the DD form.

**The spec**, from DigiByte Core v9.26.5 `src/base58.cpp` (`CDigiDollarAddress`):

    DD address = Base58Check( version (2 bytes) || 32-byte taproot output key )
    version: mainnet 0x52 0x85 -> "DD…"   testnet 0xb1 0x29 -> "TD…"   regtest 0xa3 0xa4 -> "RD…"

The 32 bytes are the witness program of the P2TR output, the same bytes inside the `dgb1p…`
address, so the two forms convert losslessly. Only taproot outputs have a DD form. DigiByte
Core's DigiDollar wallet RPCs list DD balances under the DD form of each DD-holding output.

**In the node** (`DigiDollar::toDigiDollarAddress` / `fromDigiDollarAddress` /
`normalizeAddress`): a BIP350 bech32m codec plus Base58Check, network taken from the address
itself (`dgb` ↔ DD, `dgbt` ↔ TD, `dgbrt` ↔ RD).

- **Storage and indexing stay on the `dgb1p…` form** — what the chain and DigiByte Core use,
  so balances, history and existing callers are unaffected.
- **`getrawtransaction`** adds `ddAddress` to every output that carries DigiDollar, next to
  `address`.
- **`getaddressholdings` and `listaddresshistory`** accept a `DD…` address and look it up as
  its `dgb1p…` form.
- **DigiDollar events** (`digiDollarMint` / `digiDollarTransfer` / `digiDollarRedeem`) gain
  `ddAddresses`: the DD form of each address that received DigiDollar. `addresses` is
  unchanged.

Tests use vectors computed by a separate implementation (PowerShell / .NET SHA-256) whose
bech32m and bech32 encoders reproduce the BIP350 and BIP173 reference vectors, including a real
mainnet DigiDollar output (`dgb1pwrwn938…` ↔ `DD26bf7gt…`), all three network prefixes at both
ends of the key range, and rejection of non-taproot, mis-checksummed, whitespace-wrapped and
truncated input. The CLI now links `Base58.cpp` and `crypto/SHA256.cpp`, which `DigiDollar.cpp`
needs.

### At login, all three apps are started, watched and restarted

The wallet, IPFS Desktop and the node are desktop apps started by **logon** tasks. The node's
launcher only supervised the node: IPFS Desktop was started once and never again, and the
DigiByte wallet was left to its own logon task, so if either exited nothing brought it back.

- The launcher (`-Mode LaunchNode`) now brings the stack up in dependency order — DigiByte
  wallet, IPFS Desktop, then the node once both answer — and every ~30-60 s restarts whichever
  of the three is not running, for the whole session. `stop-node.ps1` is how to stop them.
- If DigiByte is running headless (the SYSTEM updater restarts it that way, since it cannot open
  a window in the user's session), the launcher swaps it back to the wallet window right away
  instead of at the next logon. That swap now stops the daemon via RPC `stop`; it used to
  hard-kill it, which risks a chainstate reindex.

### supervisor.pause — so a restart can't land in the middle of deliberate work

Restarting everything that exits needs an off switch for things that stop the stack on purpose,
and two of those were already racing the node-only supervisor:

- **make-snapshot.ps1** stops the node and archives `chain.db`; the supervisor relaunched the
  node about 20 s later, mid-archive, so the published `chain.db` could be taken from a live
  database. make-snapshot 2.5.0 holds the pause for its whole run.
- **The maintenance updater** stops the node/DigiByte to swap exes; the supervisor could
  relaunch the old exe onto the file being replaced, failing the update on a locked file. Both
  updates, and the installer's node swap, now hold the pause.

`C:\DigiAssetWindows\supervisor.pause` stops the launcher restarting anything; it resumes when
the file goes. A file older than 6 h is treated as left behind by a crashed run and ignored.

### Windows auto-login: recommended, checked, and reminded

Without auto-login, an unattended reboot (Windows Update) leaves everything down until someone
signs in. It stays the operator's choice — the installer never blocks on it.

- **Install offers it up front** (question 2 of 3) when `Winlogon\AutoAdminLogon` is not on for
  the installing user: ENTER downloads Sysinternals Autologon, refuses to run it unless it
  carries a valid Microsoft signature, opens it for the user to type their own password, and
  re-checks; `N` carries on. The password never passes through this script — Autologon stores
  it as an encrypted LSA secret. `-SkipAutologon` suppresses the offer.
- **The check catches the quiet failures:** auto-login on for a *different* account than the
  start-up tasks belong to, an `AutoLogonCount` that will switch it off after N logons, and
  Windows 11's "only allow Windows Hello sign-in", which blocks password auto-login.
- **Reminders until it is on:** the closing summary, every maintenance run's log, and
  monitor-node's *Auto-start* line.
- **The installer sets plugged-in sleep and hibernate to Never** — asleep, a node is as down as
  after a reboot. Battery settings are untouched.
- **Maintenance repairs start-up every run:** disabled start-up tasks are re-enabled, and missing
  logon tasks are recreated for the user now recorded in `state.json` at install.
- **`monitor-node.ps1` 1.4.0** adds *Auto-start* (tasks present and enabled, auto-login on and
  permanent) and *Sleep (plugged in)*.

### Existing nodes get the win.140 defaults

win.140's installer only wrote the tool RPC allow-list into configs it created or was re-run
over, and only installs dropped the companion tools. The maintenance task (SYSTEM, every 6h)
now does both on every run:

- **`rpcallow<method>=1`** for `version`, `syncstate`, `getnodestats`, `getipfscount` and
  `shutdown` is added to `config.cfg` when missing — per key, so an explicit `=0` stands.
  Done before the binary update, so a node restarted by that update comes up with it.
- **`monitor-node.ps1`, `stop-node.ps1`, `update-node.ps1`, `memwatch.ps1`** are refreshed
  from master when they differ; a download that does not parse never replaces a working copy.

And the auto-updater no longer hard-kills the node to swap its exe. It asks `cli shutdown`
first and waits up to 2 minutes, killing only as a last resort (logged). With SQLite in
`journal_mode=MEMORY`, the old kill could leave `chain.db` torn on any update.

---

## 0.3.3-win.140 — logs that say what went wrong, and health checks that catch it

Prompted by the 2026-09-26 pool outage. `DigiAssetPoolServer.exe` went down while Caddy in
front of it stayed up, so every `/permanent/*.json` request got a 502 with an empty body. The
nodes logged `PSP permanent page 23 returned non-JSON (len=0)` and an empty
`PSP keepalive returned UNEXPECTED response:` — which reads like a parsing bug, not "the pool
is down and nothing is being pinned anywhere".

### Pool (PSP) warnings name the HTTP status and what it means

`CurlHandler::get()`/`post()` return the body for any status, so callers never saw the 502.
Each thread now records its last status (`CurlHandler::lastHttpStatus()`), and the pool client
reports it with a plain-English reading and the first 160 characters of the reply:

- **502/503/504** — front end up, pool server behind it down; nothing new can be pinned.
- **401/403** refused, **404** not found, other **5xx** a server error.
- **200 with an empty body** — names the pool-box loopback setting (`psp server
  http://127.0.0.1:14028`), the known cause when it happens on the pool box itself.

A 5xx wrapped in JSON now counts as a failure; it used to be read as "page not ready yet".

Failures are tracked as an outage: the first says nothing new will be pinned, repeats carry
`(failure 4 in a row, for 32 min)`, and recovery logs one line — `PSP pool reachable again ...
after 4 failed attempt(s) over 32 min. Assets minted during the gap may need a pool
back-fill.` Keepalive gets the same treatment, with a recovery line noting the pool may not
have counted the node online for the gap.

### IPFS timeouts say whether the daemon is cut off or the content has no provider

`IPFS node did not answer "pin/add/..."` now appends the daemon's peer count with a reading
(0 = not connected to the network; under 10 = check port 4001; otherwise the content most
likely has no reachable provider) and the IPFS job queue depth. Only computed when the
rate-limited warning actually fires.

### Installer: the operator tools' RPC calls are allowed

With no `rpcallow` lines the node refuses every RPC method, and the installer wrote none. So
on an installer-built node `DigiAssetWindows-cli syncstate` and `shutdown` were refused — which
is how `make-snapshot.ps1` failed with "did not shut down cleanly within 60s". The installer
(`setup-digiasset.ps1` 2.27.0) now adds `rpcallow<method>=1` for
`version`, `syncstate`, `getnodestats`, `getipfscount` and `shutdown`, to new configs and to
existing ones that lack them. An explicit `=0` is left alone. RPC stays loopback-only and
authenticated. **Existing nodes need the installer re-run (or those lines added) and a node
restart.**

### monitor-node.ps1 1.3.0

New checks: DigiByte height **and block hash** against digiexplorer.info / chainz (a node on a
stale fork shows as FAIL even while reporting "synced 100%"); DigiByte version (older than
9.26.4 stalls on the post-split Groestl blocks) and peer count; the DigiAsset node's height
behind DigiByte and its state, with a **stuck** flag in `-Watch` mode when the height stops
moving for 10 minutes; IPFS peers, Desktop version, bitswap blocks served; the IPFS job queue;
the pool's permanent list itself (a 502 there is the outage above); and a 10-CID sample of that
list checked with `pin/ls` to show whether pinning is keeping up.

### Snapshot scripts

`make-snapshot.ps1` 2.4.1 / `publish-snapshot.ps1` 1.5.0: wait for DigiByte and the node to
answer RPC after restarts (`-StartWaitSec`, default 600) and up to `-StopWaitSec` (default 600,
was 60) for a clean node exit; keep the CLI's output and put it in the error when shutdown is
refused. `syncstate` has no `height` field (it returns `count`/`sync`), so the chain.db height
never parsed and was always published as 0 — it now comes from `getnodestats.syncHeight`.

### Also in this release — pool federation: tooling, and the reverse-proxy bug blocking it

No binary change. Investigating whether two pools can find each other on-chain turned up a
deployment bug that made it impossible, plus a script to prove the path end to end.

#### /peer/* was 404 on the live pool — federation could never have worked

Pool-to-pool discovery is fully implemented: a pool announces itself in a `DGSP1<url>`
OP_RETURN (weekly-gated), scans the chain for other pools, keeps discovered ones in an
untrusted display-only `directory[]`, and merges explicitly-configured `poolpeers` into
`peers[]`. `/pool/stats.json` publishes both.

None of it could run. Every `/peer/*` request to the live pool returned **404**, while
`/pool/stats.json`, `/nodes.json`, `/map.json` and `/bad.json` all answered 200. The routes
are registered unconditionally in `PoolServer.cpp`, and the repo's Caddyfile template lists
`/peer/*` in its `@api` matcher — but the **resolved** Caddyfile that Caddy actually runs
predated that line.

`update-pool.ps1` downloads the Caddyfile *template* into the deploy folder. Caddy does not
read that file. `setup-caddy.ps1` resolves it — substituting domain, ports, site root — into
`C:\DigiStampPool\Caddyfile`, and nothing re-runs that step. So a template that gains a route
never reaches the running proxy, silently, forever.

`update-pool.ps1` now compares the routes in the template against the live resolved file and
reports any that are missing, with the command to fix it. It deliberately does **not**
regenerate automatically: that restarts the proxy, which a binary update should not do behind
the operator's back.

**Existing pool boxes need `setup-caddy.ps1` re-run once** before federation will work.

#### pool/deploy/verify-federation.ps1

`verify-peers.ps1` already checks that two pools which know about each other can talk. This
checks the layer beneath: that they can find each other with **no shared config**, which is
what "nobody depends on one operator" actually rests on.

Six phases — preflight (both pools up, `poolpublicurl` set and not loopback, `DGSP1`+url fits
an OP_RETURN's 78 bytes, wallet funded), optional forced announcement, on-chain verification,
confirmation wait, discovery polling, and a trust-boundary report.

Phase 3 is the point of it. A pool reporting "announced" proves nothing; the script pulls the
transaction back out of DigiByte Core, finds the OP_RETURN, decodes `DGSP1` and asserts the URL
matches the pool's own `poolpublicurl` — catching an announcement that encoded wrongly or
points somewhere unreachable.

Read-only unless `-Announce` is passed, which spends one small fee. Works with a single pool
(phases 1-4) so the announcement side can be proven before a second box exists.

The decoder has unit tests covering a real announcement, a script with no marker, an empty
script, `DGSP1` with nothing after it, a payload interrupted by non-printable bytes, an
odd-length trailing nibble, and uppercase hex.

Reading `digibyte.conf` now degrades instead of throwing: the installer ACLs it to
SYSTEM + Administrators, so a non-elevated run got an unhandled `UnauthorizedAccessException`.
It now says to re-run as Administrator and skips only the on-chain phases.

#### Known gap: nodes are not part of federation

Worth recording, because it is the difference between what exists and the goal. Pools discover
each other; **nodes do not**. A node's pool is one config line (`psp<N>server`), there is no
peer or directory awareness on the node side and no failover, so if a pool disappears its nodes
are stranded until a human edits `config.cfg`.

Closing that means a node reading `network.peers[]`/`directory[]` from the stats it already
fetches, caching them locally so they survive the pool being down, and failing over on the
keepalive path. The pool side needs no changes — it already publishes everything required.

The trust rule matters more than the code: `autoremovebad` defaults to **true**, so a pool's
`bad.json` can make nodes **unpin** content. A pool a node failed over to must be pin-only
until an operator promotes it, or chain discovery becomes a way to delete assets across the
network for the price of one transaction.

---

## 0.3.3-win.139 — a normal reorg no longer reports itself as a sync error

Found by reading the sync path rather than by a failing test, while auditing before deployment.

`mainFunction`'s recovery preamble was gated on `_hasRunOnce` — "has mainFunction been called
before" — which is true forever after the first pass. But `phaseSync()` also **returns cleanly**
when it detects a fork (`_state = REWINDING`), which is a legitimate reorg and not an error. So
every normal reorg re-entered the recovery path and logged:

```
Auto-recovered from a sync error at block <stale> (attempt 1). Cause: unknown error
```

It also rolled back a block that had never been partially written, and incremented the error
count toward the give-up threshold — all on a completely healthy node. The block number was
whatever the last real error had been, and the cause was literally "unknown error", because
`_lastError` had been cleared by the successful pass.

The gate is now `_lastPassFailed`, set only in the two catch blocks and cleared on a pass that
does not throw. The recovery preamble runs for an actual failure and nothing else.

This is pre-existing — the same structure was there before this run of work — but it directly
undermines the thing the last several releases were about. win.130 through win.132 were spent
making the analyzer's log trustworthy after a node sat dead for 4.6 hours while reporting itself
healthy; a log that cries "sync error" on every reorg is the same disease.

### Scripts and docs brought in line with the win.137 bootstrap removal

`bootstrapchainstate` no longer exists in the code, but four places still referenced it — and
one of them was **writing it into every config.cfg the installer generated**:

- `setup-digiasset.ps1` — emitted `bootstrapchainstate=1` and documented it in the generated
  config header. Both removed; the key would have sat there inert and misleading on every new
  install.
- `node/test-asset-lifecycle.ps1`, `node/test-pr26-smoke.ps1` — set `bootstrapchainstate=0`.
- `ARCHITECTURE.md` — listed it among the analyzer's config keys; now names `trackdigidollar`.
- `readme.md` — a whole "Generating a Bootstrap Image" section describing `--bootgen`, the
  vacuum-to-single-file behaviour, and how to publish a new CID. Replaced with a section on how
  this fork actually fast-syncs (the R2 snapshot, and why `make-snapshot.ps1` ships `chain.db`
  **with** its `-wal`/`-shm` after a clean stop), plus a short note recording what was removed
  and why.

### Known limitation worth checking on first deploy

The DigiDollar marker fix adopted in win.137 records `ddSyncHeight` when the sync path passes
**exactly through** the activation block (23,869,440). A node restored from the fast-sync
snapshot starts *above* that height, so it never passes through it — for those nodes the marker
has to already be present in the shipped `chain.db`, which it is only if the machine that built
the snapshot had itself run the backfill.

Nothing here can verify the published snapshot's contents. On the first restore, watch for
`DigiDollar indexing has not been run. Rewinding from ... to 23869439`. If it appears, the
snapshot needs rebuilding from a node whose marker is set; the node is not broken either way,
it just replays ~212,000 blocks once.

103/103 unit tests pass. CFG and zero absolute paths hold on all three binaries.

---

## 0.3.3-win.138 — the documented build works from a clean checkout again

win.137 removed a CI step on the reasoning that the local build did not need it. That
reasoning was wrong, and CI caught it: `libjson-rpc-cpp` genuinely does require CURL as
shipped. The local build only appeared not to need it because this machine still had
`libjson-rpc-cpp/install/*.lib` sitting there from **March** — five-month-old artifacts.
A fresh clone could not have built this project.

Two separate blockers, both now fixed in `patches/libjson-rpc-cpp-cmp0042.patch`, which is
applied by `config-libjson-rpc.bat` and by CI:

- `cmake_minimum_required(VERSION 3.0)` — CMake 4.x dropped compatibility below 3.5 and
  refuses to parse the file at all. This is why the failure looked different locally
  (CMake 4.2) than on the runner (CMake 3.31), which still accepts 3.0 with a warning.
- `cmake_policy(SET CMP0042 OLD)` — rejected outright by CMake 4.x. Already patched in
  win.133; the patch now covers both lines.

The CURL requirement itself is removed rather than satisfied: the submodule is configured
with `-DHTTP_CLIENT=NO -DHTTP_SERVER=NO`. Those are the only parts of it that link libcurl,
and this fork does not use them — it compiles its own connector,
`src/jsonrpccpp/client/connectors/httpclient.cpp`, backed by WinHTTP. Installing curl to
build a component we then replace was never the right answer, which is also why the old
`vcpkg install curl openssl` step was slow and fragile.

Verified end to end rather than assumed: `libjson-rpc-cpp/build` and `install` were deleted,
the dependency reconfigured and rebuilt from nothing with no curl anywhere, and the whole
project rebuilt with `--clean-first` against it. All 10 targets build, **103/103 unit tests
pass**, and CFG plus zero absolute paths still hold on all three binaries.

---

## 0.3.3-win.137 — second upstream sync; IPFS bootstrap dropped; asset rules enforced

Two upstream syncs' worth of work, plus the fallout from testing it. Entries for
win.130–136 follow below; this one covers the September sync.

### Merged `upstream/experimental_digidollar` (12 commits, 11 conflicts)

**The IPFS bootstrap image is gone, and this fork benefits more than upstream does.**
`main.cpp` pinned `officialBootstrap` **unconditionally on every start** — both the v7 and
v8 CIDs — whether or not the node ever restored from one. Every node this project has ever
shipped has been carrying several GB it never used. The retired CIDs move into
`oldBootstrapCIDs`, which is unpinned on start, so existing nodes **release that space on
their next run**.

Taking it costs nothing here: `--bootgen` and `Database::compactForDistribution()` existed to
build a single-file image, but this fork's fast-sync ships `chain.db` **with** its `-wal`/`-shm`
from a cleanly stopped node (`snapshots/make-snapshot.ps1`) and never used either.
`bootstrapchainstate` is gone from `example.cfg`; an existing config that still has the key is
simply ignored. Roughly everyone installs via `setup-digiasset.ps1` and the R2 snapshot, so
the IPFS fallback was paying a permanent cost for a path almost nobody took.

**A rewind that should never have happened.** `setDigiDollarSyncHeight` is now recorded when
the *normal sync path* passes the activation block, not only by `phaseDigiDollarBackfill`. A
database built by syncing **forward** claimed height 0, so the next start rewound ~212,000
blocks to redo finished work. That matters specifically here: the fast-sync snapshot ships a
prebuilt `chain.db`, so without this every node restoring from a snapshot would do that rewind
once, for nothing.

**A `std::terminate` hazard.** `Threaded::start()`/`stop()` only joined when `_running` was
set. A thread that ended on its own is still joinable, and destroying or assigning over one of
those ends the process. Both now join whenever there is something to join.

Also adopted: a stall watchdog in `ChainAnalyzer` that names the step a hung pass is waiting
on; IPFS and pool-server timeouts (a wedged daemon used to stop the analyzer on whichever
block held the next issuance); throttled IPFS warnings; and a v9 wallet requirement.

Kept over upstream where this fork diverges deliberately: `std::atomic` rather than upstream's
`volatile` flags; the **startup retry** (upstream logs CRITICAL and ends the thread — this fork
backs off and recovers, which is the win.130 fix for a node that sat dead for 4.6 hours); the
height-based error streak; the pipeline-prefetch `phaseSync`; DigiStamp pool defaults; keepalive
diagnostics; and the dashboard/WebServer/PSP shutdown ordering.

Two things the merge itself broke, both caught by building:

- `_reportResult` calls arrived without their declaration. It had been judged dead code because
  this fork's lambda already catches everything — that was wrong: `get()` also **retires** the
  future, which the previous `wait()`/erase did not.
- `CURLOPT_CONNECTTIMEOUT` does not exist in this fork's WinHTTP curl stub. Added and mapped
  onto `WinHttpSetTimeouts`' resolve+connect, so an unreachable host fails in ~10s instead of
  holding the thread for the full request timeout — 20 minutes on a pin, which was the entire
  point of upstream's change.

### Asset rule enforcement (upstream `62420c4`, `92dae26`)

A transfer of an asset whose rules a wallet-built transaction can never satisfy is now refused
before any input is chosen. Previously it was built and broadcast, failed `checkRulesPass` when
decoded, and the failure handler cleared the asset from **every** output including the change —
so sending 1 of 5 units silently destroyed all 5.

This fork had its own version and upstream credits it for the approach, but upstream's is a
superset, so **ours was removed rather than kept alongside it** (both defined
`assertTransferableAsset`; the tree would not have compiled). Upstream's adds what this fork got
wrong: our comment grouped **expiry** with KYC and vote rules as "not rejected here, because a
compliant transfer is legal." True for KYC and vote — the recipient decides — but not for
expiry, which is absolute: an expired asset can never pass validation again, so building the
transfer only destroys what is left.

It also takes chain height and time as arguments so the logic is testable without a database,
and logs a WARNING on the burn path, which previously destroyed every asset output in a
transaction with nothing written anywhere.

The nine tests arrived attached to `Google_Tests_run`, which needs a live DigiByte Core and
IPFS and so does not run on a normal build. They use the injected-state overload precisely so
they need neither, and were moved to `Unit_Tests_run` — a test that never runs is not coverage.

**Not taken:** upstream `bfef1ab` and `87b1c3a`. Both are the Linux release pipeline — a
workflow building `.deb`/`tar.gz` plus the Qt GUI, two Linux `.desktop` entries, and
`qt/CMakeLists.txt`. This fork ships Windows binaries, releases them by hand, and has
`BUILD_QT OFF` with no Qt toolchain wired.

### CI

`.github/workflows/release.yml` **removed**. It built Linux, macOS and Windows artifacts on
every `v*` tag and **had never once succeeded in 20 runs**, so every release this project cut
left a red X on the repository. It also could not produce what is actually shipped. The release
process is now documented in [docs/releasing.md](docs/releasing.md).

`windows-build.yml` fixed on two counts:

- It configured `libjson-rpc-cpp` directly and so never applied
  `patches/libjson-rpc-cpp-cmp0042.patch`, which a CMake 4.x build requires — a gap left when
  that fix moved into `config-libjson-rpc.bat` in win.133. It now applies it the same
  idempotent way.
- The `vcpkg install curl openssl` step is **gone**. It failed on every run this workflow ever
  had and was never required: `config-libjson-rpc.bat` — the documented local build, which
  works — configures that submodule with no vcpkg toolchain and no curl or openssl at all.

**103/103 unit tests pass** (was 94). Control Flow Guard, zero absolute build paths, and
published checksums all re-verified on the shipped binaries.

---

## 0.3.3-win.136 — an indented comment in config.cfg no longer stops the node starting

`Config` treated only a `#` in **column 0** as a comment, so an indented line parsed as a key:

```
   # psp2costpercent=100
```

Harmless until the config placeholder check arrived in win.134. That key contains a `#`, so
`main.cpp` logged CRITICAL and returned 1 — **the node refused to start** — with a message
describing the opposite of what happened: *"…is not a real config key … as written it does
nothing."* It was not doing nothing; it was preventing startup entirely. Indenting a comment is
an ordinary thing to do when hand-editing a config.

A comment is now any line whose first non-whitespace character is `#`; whitespace-only lines are
skipped too. Raw lines are still preserved, so comments survive write-back unchanged.

Verified against the built binary, not just the parser: the shipped `example.cfg` starts, an
indented comment containing `=` now starts, and a genuine `psp#subscribe=1` is still refused —
the check still catches the mistake it exists for. Two regression tests cover both directions.

Found by testing what a deployment would actually do rather than reading the diff.

---

## 0.3.3-win.135 — re-runnable 6→7 migration + migration coverage

win.134 removed a duplicated 6→7 migration lambda that the upstream merge introduced. That bug
got as far as it did because **nothing covered the migration path at all**.

Every statement in the 6→7 migration is now `IF NOT EXISTS` / `INSERT OR IGNORE`, matching the
fresh-create path, so a node killed part way through heals on the next start instead of erroring
forever on tables it already created.

`buildTables`' migration loop tested `dbVersionNumber >= skipUpToVersion` — a condition that
cannot change inside its own loop, because `skipUpToVersion` only ever moves inside
`lambdaFunctions[0]`, which only runs when `dbVersionNumber` is 0. It was correct, and it read
like a bug in the one function that had just produced a real one. Now tests `i`.

Adds `DatabaseMigrationTest` (5 cases): a fresh database lands on the current version, reopening
a current database does not re-migrate (**the actual regression**), repeated opens stay stable, a
version 6 database migrates forward and creates the DigiDollar tables, and an interrupted
migration is safe to re-run.

The tests were verified to have teeth: with the idempotency reverted,
`InterruptedMigrationIsRerunnable` fails while the other four still pass — the correct split,
since only that one exercises the re-run case.

`SHA256SUMS` is now written with **LF** endings. The win.134 file had CRLF, which made
`sha256sum -c` fail on every line while the hashes themselves were correct — and the release
notes tell people to run exactly that command.

---

## 0.3.3-win.134 — first upstream sync (18 commits) and the defects it introduced

Merged `upstream/experimental_digidollar` since 2026-07-22. Two upstream fixes **replaced this
fork's own attempts at the same bugs**:

- **Error classification.** win.130 fixed the "everything is Core Offline" problem the wrong
  way — it appended the real message to a still-incorrect label. Upstream checks the error
  *code*: only `ERROR_CLIENT_CONNECTOR` means unreachable, an auth failure is its own case, and
  anything else is rethrown with the node's own code and message. A healthy node answering
  "unknown method" is not a connectivity problem.
- **Sync no longer stops permanently.** win.132 gave up after 10 failures, set `STOPPED`, and
  slept until restarted — turning a long transient fault into a dead node. It now retries every
  15s. This fork's **height-based** streak reset is kept over upstream's error-text comparison,
  which counts unrelated hiccups spread over an hour as consecutive.

Also from upstream: `rpcwallet` for multi-wallet nodes; refusing to start on config keys still
holding the `#` placeholder; asset data on pruning nodes instead of an error; no longer locking
every fee coin when `storenonassetutxo=0`; a crash fix on duplicate exchange-rate publish in one
block; and `wakeBlockedAccept` — closing the acceptor does **not** unblock a thread already
inside `accept()`, which this fork's comment claimed it did.

**Four defects the merge itself introduced**, each found by building or testing:

| Defect | Impact |
|---|---|
| Duplicate `getNodeVersion` / `MINIMUM_NODE_VERSION` | Compile error |
| Duplicate DigiDollar `CREATE TABLE` block | Fresh database creation failed |
| Duplicate `_stmtReplaceExchangeRate.prepare()` | "Statement already prepared" |
| **Duplicate 6→7 migration lambda** | **Would have broken every existing node on upgrade** |

Both forks implemented DigiDollar indexing independently, so git kept both migrations. A
database already at version 7 ran the second and tried to `CREATE TABLE ddutxos` over itself.

Two further fixes the merge exposed: `Log` no longer depends on `ConsoleDashboard` (upstream
gives the cli `Log.cpp`, and pulling the dashboard in would drag `Database`/`AppMain`/`IPFS`
into a small CLI tool — it now takes a `std::function` sink); and the two migration paths threw
a bare `"Table creation failed"` while discarding the sqlite error unread, which is what made
the duplicate migration slow to find.

---

## 0.3.3-win.133 — hardened binaries and published checksums

These binaries are downloaded by the public, so this release audits what actually ships.

**Control Flow Guard was missing.** ASLR, DEP and high-entropy VA were already on as MSVC
defaults (`dumpbin`: DLL characteristics `0x8160`), but CFG is not a default and `0x4000` was
absent. Now compiled with `/guard:cf` and linked with `/GUARD:CF` — **both** are required or the
guard tables are silently never emitted. Verified `0x8160` → `0xC160` on all three binaries.
`/GS` is set explicitly so a future flag change cannot quietly drop stack cookies, and `/sdl`
adds the remaining checks.

**The exe was publishing the build layout.** It carried 15 absolute
`C:\repo\DigiAssetWindows\packages\boost...` strings, baked in by Boost's assert machinery via
`__FILE__`. `/d1trimfile:` strips the source root; those are now relative. No PDB path or
username was ever leaking. Now **0 absolute paths** in all three binaries.

**`SHA256SUMS` published with every release and verified on download.** Generated by
`tools/stage-release.ps1` so it cannot be forgotten — a checksum file published only when
someone remembers is worse than none, because the installer silently downgrades to a format
check and nobody notices. A **mismatch is fatal** and leaves the working binary untouched; a
**missing** file only warns, so rolling back still installs.

Three `std::getenv` calls were fixed rather than silenced (`/sdl` rejects it: it returns a
pointer into a shared buffer another thread can invalidate). `envFlagSet()` uses `_dupenv_s`.

`/Qspectre` is deliberately absent — it needs the Spectre-mitigated CRT, a separate Visual
Studio component every builder would have to install, for little benefit on a single-user
desktop node. `/GL` + `/LTCG` is also left off: a real speed win, but it re-optimises the whole
binary and the tests do not cover the sync path, so it wants its own release and a soak test.

---

## 0.3.3-win.132 — transient RPC hiccups no longer stop a healthy sync

A node doing the one-time DigiDollar backfill (a ~212,000 block replay) logged red CRITICALs
minutes apart, each recovered on the next pass. Chasing why they were CRITICAL turned up a worse
problem behind them.

`_errorCount` exists to catch **one block that keeps failing**, and is reset by the
`_errorCount = 0` after `phaseSync()`. But `phaseSync()` walks block by block and does not
return until it reaches the tip, so during a long catch-up that reset never runs. Unrelated
transient RPC failures — minutes apart, each recovered on the first attempt — accumulated into a
fake streak, and at 10 the node logged `Giving up`, set `STOPPED` and slept until restarted. The
box was at attempt 2 with ~55 minutes of replay left, on course to stop a sync that was making
steady progress at 64 blocks/sec. The counter now resets whenever the chain has advanced past
the previous failure.

The CRITICAL itself was pure noise. `mainFunction` re-threw with the comment *"so the Threaded
framework re-enters mainFunction() to recover"* — but Threaded's loop calls it again on the next
iteration whether or not it threw. The re-throw bought **no recovery at all**; its only effect
was reaching Threaded's catch-all, which logs everything at CRITICAL. Now reported at WARNING
with the real cause; the give-up path still logs CRITICAL.

---

## 0.3.3-win.131 — the pool server reports its build

`stats.json` gains a `version` field and the pool page footer shows it. Nothing exposed which
build `pool.digistamp.co` was running: after a deploy there was no way to confirm from outside
the box that the new binary had taken, and a peer pool on a stale build stayed invisible until
it misbehaved.

The footer shows **two** independent signals, because the site is pulled from `master` while the
binary ships in a release and the two deploy separately: **pool server**, read from `stats.json`
(proves the binary updated), and **page**, a stamp baked into `index.html` (proves the page
refreshed).

---

## 0.3.3-win.130 — a failed worker startup no longer kills the thread for good

A node was found sitting **3,194 blocks behind for 4.6 hours** while its dashboard showed
`DigiByte Core: Online`, `Initializing...` and a `100.0%` progress bar. The `ChainAnalyzer`
thread had been dead since 99 seconds after launch.

`Threaded::_threadFunction()` treated any `startupFunction()` exception as fatal: log one
CRITICAL, clear `_running`, return. Nothing ever restarted the worker. The analyzer calls
`getBlockHash()` while DigiByte Core may still be warming up, so losing that race killed
indexing for the life of the process while the rest of the node kept reporting itself healthy.

- Startup now **retries with backoff** (2s→60s) and honours `stop()`, so shutdown never waits
  out a backoff. Logging is graduated: WARNING per attempt, one CRITICAL on the third, INFO on
  recovery.
- The analyzer **waits for Core to reach the height it needs** rather than throwing at it, so
  the common warmup case never reaches the log.
- `disableWriteVerification()` moved after that wait — a startup that never completed used to
  leave `chain.db` in relaxed-durability mode with no sync running.
- The dashboard caps progress below 100% until the height actually reaches the tip (3,194 blocks
  behind out of 24 million is 99.99%, which printed as `100.0%`), and reports `INITIALIZING`
  past 120s as **STUCK** in red with the elapsed time.
- `Threaded::isRunning()` added so a watchdog can spot a dead worker.

Adds `ThreadedStartupTest`: retry after a transient failure, recovery once the dependency comes
up, staying alive while startup keeps failing, and `stop()` not hanging in the backoff.

---
## 0.3.3-win.105 — CRITICAL: fix win.104 crash (CurlHandler use-after-free)

win.104 crashed both the node (heap corruption, `0xc0000374`) and the pool
(access violation, `0xc0000005`) after running a while. Root cause: the
asset_features merge added `curl_easy_cleanup()` calls in `CurlHandler`'s `get`,
`post`, `getDownload`, `postDownload` — but those use a **reused thread-local
handle** (`tl_curl`). Cleaning it up without nulling `tl_curl` left a dangling
pointer that the next HTTP call reused via `curl_easy_reset()` → use-after-free.
`post()` did it on **every** call (success path too); the others on
timeout/abort. Both node and pool make constant HTTP calls, so both corrupted
their heap; the delay is because a POST or a timeout has to happen first.

Fix: a `discardHandle()` helper that cleans up **and nulls** `tl_curl`, used on
the error/timeout paths; successful transfers keep the handle for reuse (as
before win.104). Also freed a `postFile` handle leak. **Anyone on win.104 should
update immediately.**

---

## 0.3.3-win.104 — upstream asset_features (PR26) + chain-split regression tests

Folds the tested upstream **asset_features** work (DigiAsset Core's v1.0.0 branch,
PR #26) into master, plus the Windows fixes and new tests it needed:
- **New asset RPCs:** `issueasset`, `reissueasset`, `burnasset`, `sendasset`,
  `sendmanyassets`, `getwalletbalances`, `getnewaddress`.
- **TCP event stream** (`EventBroadcaster`, config `eventport`) broadcasting
  newBlock + asset-activity events; legacy `OldStream` removed.
- **Windows fixes:** guarded the POSIX InstanceLock fd under `#ifndef _WIN32`;
  implemented real WinHTTP **multipart `postFile`** (so `issueasset`-with-media
  uploads on Windows) — the stub curl only declared the mime API before.
- **Chain-split-2026 regression tests** (unit suite now **66/66**): asserts the
  Groestl block 23,751,096 (legacy version `0x00000400`) parses cleanly, and that
  scriptPubKey address extraction works for both v7 plural `addresses[]` and
  v8/8.22+ singular `address`. Fixtures in `tests/fixtures/chain-split-2026/`.

**chain.db unchanged** (dbVersion still 6) — existing nodes update with **no
resync**. Held at 0.3.3 (not 1.0.0): per upstream, a real 1.0.0 also needs the two
new PSPs, which are not done yet. Qt GUI not built on Windows (`BUILD_QT` off).

---

## 0.3.3-win.103 — clean RPC error messages (no double-wrapping)

`DigiByteException::parseMessage()` wrapped every thrown message in
`Error during parsing of >>…<<`, even plain human strings that RPC handlers
throw (e.g. `Domain Burned`). The CLI then re-parsed the response and wrapped it
again, producing the nested
`Error during parsing of >>Error during parsing of >>Domain Burned<<<<`.
`parseMessage()` now passes a non-JSON message through unchanged and only emits
the "Error during parsing of" diagnostic when the input actually looks like a
JSON payload (`{…`) that failed to parse. Also guards a latent `ret[0]` crash on
an empty message. Cleans up **all** RPC error messages, not just the domain one.

---

## 0.3.3-win.102 — accurate sync auto-recovery diagnostics

The auto-recovery log line could report **"block 0 … Cause: unknown error"**
when the exception was thrown from the recovery preamble (the
`getBlockHeight` / `getBlockHash` / `clearBlocksAboveHeight` calls) rather than
from `phaseSync` — e.g. a `Database Exception: SQL command failed`. That path
never set `_lastError`/`_lastErrorHeight`, so the real cause was lost and you had
to correlate it with the separate framework CRITICAL line. `mainFunction()` now
wraps its **entire** body in the capture try/catch (plus a `catch(...)` and a
`typeid` fallback for an empty `what()`), so every recovery names the **real
cause and a real block height**. No behavior change to recovery itself.

---

## 0.3.3-win.101 — getdomainaddress reports burned domains

`getdomainaddress` now reports a burned domain (registered, but its controlling
asset has no holders — swept by a non-DigiAsset-aware wallet) as **"Domain
Burned"**. Previously that case escaped to the generic handler and came back as
*"Unexpected Error,"* so callers couldn't tell a burned domain from an actual
node error/outage (RPC method + its HTML reference page updated). All targets
rebuilt at win.101.

---

## 0.3.3-win.100 — pool dashboard header fix

Fixes the pool server console dashboard scrolling its name/version header off
the top. `PoolDashboard::render()` hardcoded the header at 10 rows, but the
header actually emits ~13, so the log area overran the window by a few lines
each frame and the console scrolled. It now counts the actual header rows
emitted and sizes the log area from that (matching how the node's
`ConsoleDashboard` sizes itself), so the header stays pinned. Rebuilt all
targets at win.100.

---

## 0.3.3-win.99 — merge upstream mctrivia/development

Integrated 117 upstream commits from `mctrivia/development` (DigiAsset Core 0.3.3)
into the Windows fork, preserving all Windows functionality. Highlights: upstream
`DigiAssetConstants` refactor, single-instance guard (ported to a Windows named
mutex), DigiByte Core wallet-version detection + bootstrap selection, SQLite WAL
mode with a dedicated checkpoint connection (WAL checkpoint wired into the sync
loop + a 60s idle timer), and the RPC bind-before-spawn fix. Built at C++20 on
MSVC (upstream uses designated initializers). Fully validated: builds clean,
63/63 unit tests, live asset-era resync, and an existing production chain.db loads
with **no rebuild** (schema unchanged - existing nodes update cleanly). Full change
record + decisions in **[INTEGRATION-mctrivia.md](INTEGRATION-mctrivia.md)**.

---

## 0.3.0-win.98 — Node Console on :8090

The built-in web UI (http://localhost:8090) is no longer a static RPC doc dump —
it's a live **Node Console**, loopback-only.

- **New live endpoint** `GET /api/status.json` (`src/WebServer.cpp`) — reads the
  same null-safe subsystems the terminal dashboard uses: sync height + chain tip
  + progress, DigiAssets indexed + latest issuances, IPFS/bitswap serving stats,
  permanent-storage coverage, service health (Core/DB/IPFS/RPC/Web), external IP,
  uptime. Never cached; safe to poll.
- **New dashboard** (`web/index.html`) — a polished dark console with a live
  **Dashboard** tab (polls every 3s, client-side blocks/sec, offline banner) and
  an elegant, searchable **RPC Reference** tab with a "how to call these" primer
  (DigiAsset CLI @14024 vs Core CLI @14022), per-method interface hints, and
  copy-paste examples.
- **27 new method docs** — every DigiAssets RPC method
  (`listassets`, `getassetdata`, `syncstate`, `getexchangerates`, the `async*`
  trio, …) now has an accurate reference page generated from the actual source.
  Previously these were broken links upstream.
- **Full parity with the terminal dashboard** — pool reachability + online node
  count, hosting/payment status, payout address and balance now flow through the
  shared `NodeStats` singleton (written by the console's existing background
  checks) so the web console shows them too, plus a live ETA. New **Pool &
  Payouts** card.
- **Same look as pool.digistamp.co** — animated constellation + drifting aurora
  background, translucent cards, matching dark palette. Pauses when hidden and
  respects `prefers-reduced-motion`.
- **Full DigiByte node + wallet stats** — new **DigiByte Network** card (chain,
  peers connected, verification progress, difficulty, on-disk size, Core
  version) and **DigiByte Wallet** card (balance, unconfirmed, immature, tx
  count, encrypted/locked state) via a throttled Core RPC cache
  (`getblockchaininfo`/`getnetworkinfo`/`getwalletinfo`) in `/api/status.json`.
- **Web assets now ship to nodes** — `web.zip` is a release asset;
  `update-node.ps1` and `setup-digiasset.ps1` download + extract it beside the
  exe (the `web/` folder was never deployed before, so :8090 served nothing on a
  real node box).

## 0.3.0-win.90 through win.97

### Tooling (ships from master)
- `pool/deploy/provision-peer-pool.ps1` — all-in-one: turn a based box into a
  public pool + pair it with an existing pool in one command. Plus `add-peer.ps1`
  (wire to a peer), `verify-peers.ps1` (test the link, `-TestAnnounce`, self-test).

### win.97 — on-demand on-chain announce test
- New token-gated `POST /peer/testannounce` forces one on-chain announcement now
  (bypassing the weekly gate) and returns the txid, or the exact failing step
  (createrawtransaction / fundrawtransaction / sign / send). Run it via
  `verify-peers.ps1 -TestAnnounce` to validate the on-chain path on a live pool
  without waiting a week. `onchainAnnounce()` refactored to a forceable
  `doOnchainAnnounce()` returning a result string. Peer/discovery HTTP layer was
  also runtime-verified with two local instances this cycle.



### win.96 — on-chain pool discovery + network map/site
- **On-chain discovery (phase 2):** pools find each other with NO seed by
  announcing their URL in a DigiByte `OP_RETURN` (weekly, `DGSP1` magic) and
  scanning new blocks for others' announcements (forward-only from the tip).
  Still display-only + probe-validated. Config `poolonchain` (default 1); uses
  the pool wallet (`poolwalletpassphrase` to unlock) - skips gracefully if it
  can't fund/sign.
- **Site + map:** the landing-page world map now shows the WHOLE network - this
  pool's nodes (blue) plus peer/discovered pools' nodes (amber), with a "part of
  a network of N pools, M nodes worldwide" banner driven by `stats.json`'s
  `network.totalPools` / `network.directory`.



### win.95 — automatic pool discovery (seed + gossip, display-only)
- Pools now **auto-discover** each other over the network: a new pool announces
  its public URL to a seed (`poolseed`, defaults to the flagship) and gossips
  `GET /peer/list` until it has the whole directory. `stats.json` gains
  `network.totalPools` + `network.directory`, and all pools' nodes show on one
  map. **Display-only + untrusted** — discovered pools are NOT used for list
  mirroring or payout dedup (that stays gated to the explicit `poolpeers` +
  token). New open endpoints `GET /peer/list`, `POST /peer/announce`; config
  `poolpublicurl` (written by setup-caddy from -Domain), `poolseed`. See
  POOL-SETUP.md.



### win.94 — peer-aware independent pools
- Two (or more) independent pools (each own wallet + payouts) can now be **aware
  of each other**. New token-gated pool API — `GET /peer/status`, `/peer/ledger`,
  `/peer/assets` — and a background sync that: shows the **combined network** on
  the site/stats, **mirrors the permanent list** so both fleets pin the same
  content, **merges nodes onto one map** tagged by pool, and **coordinates
  payouts** so an operator served by both pools isn't paid twice in a period.
  Config: `poolpeers`, `poolpeertoken`, `poolpeerpayoutdedupe`. See POOL-SETUP.md.



Recent releases. Binaries are published on the
[Releases](https://github.com/chopperbriano/DigiAssetWindows/releases) page;
update with `update-node.ps1` (node), `update-binaries.ps1 -Force -IncludePool`
(pool), or `update-pool.ps1` (whole pool box).

### win.93 — clearer errors
- `CurlHandler::exceptionTimeout::what()` had the wrong signature so it never
  overrode `std::exception::what()`; a connection timeout logged the useless
  "Unknown exception" (MSVC default). Now reports "request timed out", so an
  unreachable pool reads clearly in the log.

### win.92 — timestamped + colorized logs
- Node + pool dashboards prefix each on-screen log line with the time
  (`MM-DD HH:MM:SS`); the node **log file** now carries a full
  `YYYY-MM-DD HH:MM:SS` timestamp (it had none).
- The pool log is now colorized by severity (red = FAIL/ERROR/CRITICAL,
  yellow = WARNING/TIMEOUT/locked, green = SENT), matching the node.

### win.91 — memory audit
- `_geoCache` in the pool no longer grows without bound (rebuilt each refresh to
  the active-node set).
- RPC cache size accounting now adjusts on overwrite so the 100 MB cap holds.

### win.90 — chain.db self-heal
- A torn/half-built `chain.db` (e.g. after a power loss during the relaxed-
  durability sync) no longer FATALs with `table "assets" already exists`.
  Idempotent schema build (`CREATE TABLE IF NOT EXISTS` / `INSERT OR IGNORE`), a
  `PRAGMA quick_check` + defensive version read that rebuilds an incoherent DB in
  place, and a `main.cpp` fallback that renames a corrupt file aside and rebuilds
  from scratch (chain.db is re-derivable) instead of dying.

### Tooling + docs (ship from `master`, not the binaries)
- **Node:** `update-node.ps1` (simple node-only updater), `memwatch.ps1` (leak
  detector). Installer (`setup-digiasset.ps1` v2.18.0) now offers wallet
  encryption, attempts UPnP port-forward, and asks full-vs-lean service node.
- **Pool/deploy:** `update-pool.ps1` (one-command pool-box update + live-site
  refresh), `diagnose-website.ps1` (why is Caddy down), `verify-pool-stack.ps1`
  (RPC/index/reindex-trap health check). `setup-caddy.ps1` now pins Caddy's cert
  store (fixes the SYSTEM-task "works by hand, dies as a task" bug) and removes
  the default 3-day task time limit; `start-digistamp.ps1` always restarts the
  website and exits cleanly.
- **Fleet:** `snapshots/snapshot-digibyte-datadir.ps1` provisions nodes from a
  built, indexed datadir over the LAN — no reindex, no re-sync.
- The pool landing page gained a visual "how it works" journey + an **animated
  network map**.

---

## 0.3.0-win.4

### Executable renamed
- Main executable renamed from `digiasset_core.exe` to `DigiAssetWindows.exe`
- CLI renamed from `digiasset_core-cli.exe` to `DigiAssetWindows-cli.exe`

### Integrated web server
- Web UI server (Boost Beast HTTP) is now built into the main executable —
  no need to run `digiasset_core-web.exe` separately
- Serves the web UI on configurable port (`webport`, default 8090)
- Dashboard displays web server status, clickable link, and external IP

### Console dashboard
- In-place TUI replaces scrolling log output (VT100 escape sequences)
- Fixed sections: header with version, services status, sync progress with
  speed/ETA/progress bar, asset count, and recent log messages
- Color-coded log messages by severity level

### Sync performance
- Parallel block prefetch pipeline (4 RPC workers with independent connections)
- In-memory non-asset UTXO cache eliminates RPC fallback during sync
- Thread-local CURL handle pooling (WinHTTP connection reuse)
- SQLite tuning: 256MB page cache, memory-mapped I/O, temp_store=MEMORY
- Pre-asset blocks (~1000 blocks/sec), asset blocks (~100-200 blocks/sec)

### Other improvements
- Configurable RPC thread pool size (`rpcthreads`, default 16)
- IPFS idle polling reduced from 500ms to 100ms
- `DigiAssetRules::operator==` made const (C++20 compatibility)

---

## 0.3.0-win.1 through win.3 (initial port)

---

## New Files

### `src/curl/curl.h`
Minimal libcurl API header declaring only the types, enums, and function
signatures actually used by DigiAsset Core. Allows the codebase to `#include
<curl/curl.h>` without installing libcurl.

### `src/curl_stubs.cpp`
Full WinHTTP-backed implementation of the libcurl API subset:

- **Persistent connections** — `CurlHandle` stores `HINTERNET hSession` and
  `HINTERNET hConnect` and reuses them across `curl_easy_perform()` calls on
  the same `CURL*` handle. Eliminates a TCP+HTTP handshake on every RPC call to
  DigiByte Core, reducing per-call overhead significantly.
- **Reconnect-on-stale** — if a keep-alive connection goes stale the request
  is retried once with a fresh connection handle before returning an error.
- **Auth header injection** — user:password credentials embedded in the URL
  are Base64-encoded and sent as an `Authorization: Basic` header.
- **Correct error mapping** — `ERROR_WINHTTP_CANNOT_CONNECT` and
  `ERROR_WINHTTP_CONNECTION_ERROR` map to `CURLE_COULDNT_CONNECT`, whose
  `curl_easy_strerror()` string (`"Could not connect to server"`) matches the
  substring checked by `IPFS::_command()` so that a non-running local IPFS
  daemon is silently ignored rather than logged as CRITICAL errors.

### `src/openssl/bio.h` and `src/openssl/evp.h`
Stub OpenSSL headers providing the minimum type definitions needed to compile
the jsonrpccpp HTTP connector without installing OpenSSL.

### `src/openssl_stubs.cpp`
No-op implementations of the OpenSSL BIO and EVP functions referenced by
jsonrpccpp's HTTP connector. The connector's SSL code path is not exercised
(all connections are plain HTTP to localhost/LAN endpoints), so stubs suffice.

### `src/sqlite3.h` and `src/sqlite3.c`
Real **SQLite 3.47.2 amalgamation**. Replaces the previous stub that returned
`SQLITE_DONE` from every statement, causing `Database::getBlockHeight()` to
throw "Database Exception: Select failed" on startup. Compiled directly as part
of the project — no separate library or DLL needed.

### `src/jsonrpccpp/`
Vendored source copy of the libjsonrpccpp `common`, `client`, and `server`
modules, with a custom `src/jsonrpccpp/common/jsonparser.h` that bridges to the
locally-installed jsoncpp headers. Eliminates the system package dependency.

---

## Modified Files

### `CMakeLists.txt` and `src/CMakeLists.txt`
- On MSVC: select the stub/vendored sources instead of system packages
- Link `winhttp.lib`
- Add Windows-specific preprocessor definitions
- Compile `src/sqlite3.c` as a direct source unit

### `src/Database.h` and `src/Database.cpp`

**Transaction nesting guard** — Added `int _transactionDepth = 0` member.
`startTransaction()` increments the counter and only issues `BEGIN TRANSACTION`
when depth goes from 0 → 1. `endTransaction()` decrements and only issues
`END TRANSACTION` when depth returns to 0. This prevents a nested call (e.g.
from block-level batching inside a pre-existing transaction) from prematurely
committing an outer transaction.

**Write verification bypass** — When `verifydatabasewrite=0` is set in
`config.cfg`, the database now executes:
```
PRAGMA synchronous = OFF
PRAGMA journal_mode = MEMORY
```
This eliminates the `fsync()` / file-flush overhead on every SQLite write,
which was the dominant bottleneck during initial blockchain sync. Estimated sync
time dropped from ~4 days to approximately 26 hours.

### `src/ChainAnalyzer.cpp`

**Block-level transaction batching** — All database writes for a single block
are wrapped in one `startTransaction()` / `endTransaction()` pair inside
`phaseSync()`. For dense blocks with many transactions this reduces the number
of SQLite `BEGIN`/`COMMIT` round-trips from O(txcount) to 1.

**Cleanup** — Removed temporary debug `cerr` statements; restored
`startupFunction()` to its original exception-propagation pattern.

### `src/RPC/Server.h` and `src/RPC/Server.cpp`

Removed the `ctorInitTrace()` static-initializer scaffolding that was added
during early debugging (it served no runtime purpose). Removed all temporary
`std::cerr << "DEBUG:"` statements. The constructor now logs a single
`"RPC Server listening on port N"` message through the normal `Log` subsystem.

### `src/main.cpp`

- Log level for file output restored to config-driven value
  (`config.getInteger("logfile", Log::WARNING)`)
- RPC server launched in a detached thread that calls `server->start()`
  (previously had a no-op lambda during debugging)
- Chain Analyzer start wrapped in try/catch that logs via `Log::CRITICAL`
- All temporary debug output removed

### `src/CurlHandler.cpp`, `src/Threaded.cpp`, `src/crypto/SHA256.cpp`, `src/utils.cpp`, `src/utils.h`, `src/RPC/Cache.h`

Miscellaneous Windows/MSVC compatibility fixes:
- Missing `#include` directives for standard headers
- `int`/`size_t` signed-unsigned comparison warnings treated as errors under MSVC
- Platform-specific preprocessor guards (`#ifdef _WIN32`)
- `constexpr` and `inline` specifier adjustments for MSVC conformance

---

## CLI, Web, and Test Targets

### `cli/CMakeLists.txt`
Rewrote for Windows: uses WinHTTP curl stubs and local jsonrpccpp sources
on MSVC instead of `find_package(CURL)`. Builds `digiasset_core-cli.exe`.

### `web/CMakeLists.txt`
Added Boost 1.82.0 NuGet include path so Boost Beast headers are found.
Added `_WIN32_WINNT` definition. Builds `digiasset_core-web.exe`.

### `tests/CMakeLists.txt`
- Uses C++20 on MSVC (required for designated initializers in test code)
- Added `/Zc:char8_t-` flag to preserve `u8""` as `const char[]`
- Links Windows-specific libraries (winhttp, jsoncpp_static, jsonrpccpp)

### `tests/Base58Tests.cpp`
Changed `std::uniform_int_distribution<uint8_t>` to `unsigned int` —
MSVC's STL does not allow `uint8_t` as a distribution type.

### `src/DigiAssetRules.h` and `src/DigiAssetRules.cpp`
Made `operator==` `const` to fix C++20 ambiguity with gtest's
`EXPECT_TRUE` macro (C++20 synthesizes reverse `operator==` candidates).

---

## Configuration

Add the following line to `config.cfg` to enable the write-performance mode
(recommended during initial sync; safe to leave on for normal operation if you
do not need crash-safe durability):

```
verifydatabasewrite=0
```

---

## Build Requirements (Windows)

- Visual Studio 2022 (Community or higher), C++ desktop workload
- CMake 3.20+
- Boost (installed via the project's NuGet restore, or manually to `src/boost/`)
- jsoncpp (header-only path expected at `src/jsoncpp/` or system include)
- No other external libraries required — curl, OpenSSL, SQLite3, and
  jsonrpccpp are all provided by vendored sources in this repository
