# Run your own DigiStamp pool

This is the **pool operator** guide: how to stand up and run a Permanent Storage
Pool that other people point their nodes at, and (optionally) pays them DGB for
hosting DigiAsset content.

> **You almost certainly don't need this.** The **DigiStamp pool**
> (`pool.digistamp.co`) is already run for you — just install a node with
> **[NODE-SETUP.md](NODE-SETUP.md)** and it joins automatically. This doc is only
> for the (rare) case of running your *own* separate pool server.

A pool is one extra program — `DigiAssetPoolServer.exe` — that runs alongside a
normal node stack. It keeps the canonical asset list, accepts node
registrations, verifies that registered nodes really host the content, and (if
you enable it) pays them from your DGB wallet.

For the full architecture and every config key, see **[pool/README.md](pool/README.md)**.
For the HTTPS/landing-page details, see **[pool/deploy/README.md](pool/deploy/README.md)**.
This page is the start-to-finish happy path.

---

## What you need

- A **Windows** PC/VM that stays on (the pool server is Windows-only for now).
- A **domain name** you control (e.g. `pool.example.com`) with an **A record**
  pointing at the server's public IP — so nodes can reach `https://pool.example.com`.
- Inbound **TCP 80 + 443** reachable from the internet (for HTTPS via Caddy).
- The node stack (DigiByte Core + IPFS) on the same box — step 1 sets that up.
- A **DGB wallet** if you intend to pay hosts (you can run registration-only first).

---

## 1. Install the node stack (DigiByte + IPFS + node)

The pool server verifies nodes over IPFS and reads the chain + sends payouts over
DigiByte Core's RPC, so it needs both running locally. The easiest way to get
them (plus a node of your own) is the standard one-line installer. In an
**Administrator PowerShell**:

```powershell
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/setup-digiasset.ps1 -OutFile "$env:TEMP\setup-digiasset.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\setup-digiasset.ps1"
```

That installs the **DigiByte wallet**, **IPFS Desktop**, and a **node** as GUI apps
that open when you log in. For an always-on pool box, set the machine to auto-login
with **[Sysinternals Autologon](https://learn.microsoft.com/sysinternals/downloads/autologon)**
(see [NODE-SETUP.md](NODE-SETUP.md#auto-start--running-it-unattended)). Let DigiByte
finish syncing before you enable payouts.

## 2. Get `DigiAssetPoolServer.exe`

Download `DigiAssetPoolServer.exe` from the
[Releases](https://github.com/chopperbriano/DigiAssetWindows/releases) page and
put it in `C:\DigiAssetWindows` (next to the node), **or** build it from source
(`cmake --build build --config Release --target DigiAssetPoolServer`).

## 3. Write `pool.cfg`

Create `C:\DigiAssetWindows\pool.cfg`. Reuse the **same** `rpcuser`/`rpcpassword` that
the installer put in `C:\DigiByte\digibyte.conf` so the pool can reach
DigiByte Core. Minimal starting config:

```ini
poolport=14028
pooldbpath=pool.db
ipfspath=http://localhost:5001/api/v0/

# DigiByte Core RPC (copy from C:\DigiByte\digibyte.conf)
rpcuser=digiasset
rpcpassword=PASTE_THE_SAME_PASSWORD_HERE
rpcport=14022

# Public donation address shown on your pool page. GENERATE IT FROM THE POOL
# WALLET so donations land in the same wallet payouts spend from (one pot):
#   digibyte-cli -datadir=C:\DigiByte -conf=C:\DigiByte\digibyte.conf getnewaddress "treasury"
# (setup-pool.ps1 does this for you.) Its balance is read from a public explorer.
pooldonationaddress=A_GETNEWADDRESS_FROM_YOUR_POOL_WALLET
pooladdrapiprefix=https://digiexplorer.info/api/address/
poolexplorertxprefix=https://digiexplorer.info/tx/

# Payouts OFF until you have funded a wallet and run a smoke test (see step 6).
poolpayouts=0
poolpayoutpercent=10
poolpayoutperiodhours=24
# The wallet payouts come from (required), and pay every period without pressing [E]
poolrpcwallet=DigiAssetWindows-Wallet
poolautopayout=1

# Who gets paid (see pool/FAIRNESS.md). A cap on paid nodes is what keeps a
# node's share worth having as more nodes join; 0 means no cap.
poolmaxpaidnodes=10
poolreplicas=3

# Identity proof (win.155+): a node signs a one-time nonce with its IPFS key, so
# nobody can register someone else's IPFS node for payouts. With
# poolrequireidentity=1 only proven nodes are paid; nodes registered before the
# requirement was turned on are paid for 30 more days while they update. The
# 30 days start the first time the pool runs with both set to 1; turning
# poolrequireidentity off clears that date, so turning it back on starts a new
# 30-day grace period.
# Needs kubo 0.25+ on the pool box and on the nodes.
poolidentity=1
poolrequireidentity=1
```

Every key (and the payout options) is documented in
**[pool/README.md](pool/README.md#pool-operator-setup)**.

## 4. Start the pool

From an **Administrator PowerShell**, use the helper in `pool/deploy/`:

```powershell
powershell -ExecutionPolicy Bypass -File .\start-digistamp.ps1
```

It waits for DigiByte Core's RPC, checks IPFS is up, launches
`DigiAssetWindows.exe` + `DigiAssetPoolServer.exe`, and makes sure the website
task is running. Safe to re-run. The pool exe shows a live dashboard —
`[P]` previews payouts, `[E]` executes them (both covered in step 6).

## 5. Publish it over HTTPS

Nodes connect to `https://<your-domain>`, but the pool exe only speaks plain HTTP
on 14028. Put Caddy in front to terminate TLS and serve the landing page. From
`pool/deploy/`, in an **Administrator PowerShell**:

```powershell
powershell -ExecutionPolicy Bypass -File .\setup-caddy.ps1 -Domain pool.example.com
```

Caddy auto-obtains a certificate, serves `site/index.html` (donation QR + treasury
balances + payout ledger + the **world map of nodes**), and reverse-proxies the
pool API routes to `127.0.0.1:14028`. DigiByte's RPC port is never exposed. Give
it 10-30 s on first run for the certificate. Details:
**[pool/deploy/README.md](pool/deploy/README.md)**.

## 6. Fund it and turn on payouts

The key thing to understand: **`[E]` spends from the pool box's DigiByte Core
wallet** (`poolrpcwallet`), and the budget is `poolpayoutpercent`% of *that
wallet's* **spendable** balance: the sum of its confirmed, unlocked outputs
(`listunspent`), not `getbalance`, which also counts coins the node has locked
to protect assets. It does **not** spend from the `pooldonationaddress` label.

**Recommended (one pot):** because `pooldonationaddress` was generated *by the
pool wallet* (step 3 / `getnewaddress`), donations land straight in the wallet
`[E]` spends — nothing to sweep. Fund it by pointing donors at that address.

> **Advanced (two pots, cold treasury):** if you'd rather keep donations in a
> separate cold wallet, set `pooldonationaddress` to that cold address instead —
> but then it's a *display-only* label and you must **manually sweep DGB from the
> cold treasury into the pool box's wallet** to fund payouts. Only do this if you
> understand the trade-off; the one-pot default is simpler and can't be mixed up.

Then:

1. Make sure the pool wallet has DGB and DigiByte Core is **synced + unlocked**.
2. Set `poolpayouts=1` in `pool.cfg` and restart the pool exe.
3. Press `[P]` to **preview** (read-only): eligible nodes, budget, per-node amount.
4. Press `[E]` to **execute** — it re-validates and asks Y/N before sending.

A node is eligible only if it was verified (reachable) in the last 24 h, has
< 3 consecutive verification failures, and was seen in the last 7 days. With
`poolrequireidentity=1` it must also have proven its IPFS identity (or be inside
the 30-day grace period above). Each IPFS identity is paid **once**, however
many addresses it has registered from (a router restart makes a new row), and
only under the secret that owns it. Among eligible nodes, the storage plan then
picks who is paid and how much (`poolmaxpaidnodes`, `poolreplicas`; see
[pool/FAIRNESS.md](pool/FAIRNESS.md)).

## 7. Keep it running

- **Verify the whole stack** — run `pool/deploy/verify-pool-stack.ps1` any time you
  touch a config. It cross-checks that `digibyte.conf`, `config.cfg`, and `pool.cfg`
  agree on the RPC handshake, confirms DigiByte Core is reachable + synced, and that
  the **required** settings (`txindex`, `deprecatedrpc=addresses`, `prune=0`, RPC
  tuning, wallet) are present — these are cheap to add and never need a `-reindex`.
  `-Fix` (elevated) appends any missing required setting. Optional *service-node*
  indexes (`coinstatsindex`, block/bloom filters, `digidollarstatsindex`) are
  reported but not required for the pool; add them only with
  `-Fix -IncludeServiceIndexes`, which triggers a **one-time background index build
  (not a `-reindex`)** — Core stays online while it catches up. Never run a full
  `-reindex` on the nearly 25M-block chain to add an index; you don't need to.
- **Auto-updates** — because `DigiAssetPoolServer.exe` lives in `C:\DigiAssetWindows`, the
  node's maintenance task keeps it **in sync with the node**: when a new release
  ships, it stops the pool, swaps the exe, and restarts it (the pool + node are
  released together). You can also update on demand with
  `update-binaries.ps1 -IncludePool`.
- **Backups** — `pool/deploy/backup-digistamp.ps1` snapshots `pool.db` (the
  ledger + registrations), configs, and the DigiByte wallet, rotating the newest
  few. Best run while stopped. See [pool/deploy/README.md](pool/deploy/README.md).
- **Auto-start on boot** — register a logon task that runs
  `backup-digistamp.ps1` then `start-digistamp.ps1` (snippet in the deploy README).
- **Advertise it** — other pools find yours on their own (seed, gossip and
  on-chain announcements, see
  [Automatic discovery](#automatic-discovery-pools-finding-each-other-on-the-network)),
  but that directory is display-only: nodes still join a pool only when their
  operator points `psp2server` at it, so share the URL. A copy-paste "join my
  pool" snippet is in
  [pool/README.md](pool/README.md#advertising-your-pool-join-my-pool-snippet).

---

## Running two independent, peer-aware pools

You can run **two (or more) independent pools that are aware of each other**. Each
pool stays fully self-contained — its **own wallet, own treasury, own payouts** —
so an operator is paid by their pool for the hosting they provide, whenever that
pool's treasury has funds. The peer link makes the pools *cooperate* without
sharing a wallet.

Set these on **each** pool's `pool.cfg` (each pool lists the other):

```ini
# Comma-separated peer pool base URLs (HTTPS). Unset = peer feature off.
poolpeers=https://pool-b.digistamp.co
# Shared secret both pools present on /peer/* calls. Use the SAME value on both.
poolpeertoken=<a long random shared secret>
# 1 (default) = don't pay an address a peer already paid this period; 0 = disable.
poolpeerpayoutdedupe=1
```

What each pool then does, every ~15 min, over the peers' public HTTPS URLs:

- **Liveness + unified view** — polls each peer's `GET /peer/status`; the landing
  page / `stats.json` show the **combined** network (`network.pools`, total nodes,
  treasury, paid) and each peer's up/down.
- **Shared permanent list** — mirrors each peer's `GET /peer/assets` into its own
  list (`INSERT OR IGNORE`), so **both fleets pin the identical content** — the
  real redundancy: if a whole pool goes down, its assets are still pinned by the
  other pool's nodes.
- **Nodes on one map** — merges each peer's nodes into the world map, tagged by
  pool.
- **Payout coordination** — before `[E]` pays, it checks each peer's
  `GET /peer/ledger`; an address a peer already paid this period is skipped (so an
  operator served by both pools isn't double-paid). A peer that's unreachable at
  payout time is skipped (you still pay) — availability over strict coordination.

The `/peer/*` endpoints are **token-gated** (must match `poolpeertoken`; if unset
they're open read-only). They ride over the same Caddy HTTPS front end as the rest
of the API — no extra ports.

### One command: stand up a NEW peer pool

On a box that already has the base installed (`setup-digiasset.ps1`, DigiByte
synced), `provision-peer-pool.ps1` does everything else - installs the pool exe,
writes `pool.cfg`, sets up Caddy + HTTPS for your domain, turns on payouts +
discovery, pairs with an existing pool, starts it, and verifies:

```powershell
# get the script, then run it (it prompts for anything you omit):
iwr https://raw.githubusercontent.com/chopperbriano/DigiAssetWindows/master/pool/deploy/provision-peer-pool.ps1 -OutFile "$env:TEMP\prov.ps1" -UseBasicParsing; powershell -ExecutionPolicy Bypass -File "$env:TEMP\prov.ps1" -Domain yourpool.com -PeerUrl https://pool.digistamp.co
```

It prints the **shared token** and the exact `add-peer.ps1` line to run on the
OTHER pool so both are aware of each other. Then fund the wallet (the treasury)
and forward the router ports. Everything below is what it does under the hood.

### Pair with an already-deployed pool — the easy way

If pool #2 is already deployed and running, wire your pool to it in one command
(run on your pool box; get the scripts first with `update-pool.ps1`):

```powershell
powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\pool\deploy\add-peer.ps1 `
  -PeerUrl https://pool-b.digistamp.co -Token "<the shared secret>"
```

`add-peer.ps1` edits `pool.cfg` (adds the peer + token + dedup, clean whole-line
values), makes sure Caddy proxies `/peer/*` (patches + reloads it if needed),
restarts the pool exe, and runs `verify-peers.ps1`. **Run it on the OTHER pool too**
(with *your* URL and the *same* token) so both are aware of each other. Both pools
must share the identical `poolpeertoken`.

**Self-test before you even have a second pool:** point the checker at your OWN
public URL to prove the `/peer/*` API, the Caddy route, and the token all work end
to end:

```powershell
C:\DigiAssetWindows\pool\deploy\verify-peers.ps1 -PeerUrl https://pool-a.digistamp.co -Token "<token>"
```

### Deployment runbook (what add-peer.ps1 does, step by step)

Do this once you have pool #1 already running (sections 1-6 above).

1. **Stand up pool #2** on its own box, exactly like pool #1: its own `pool.cfg`
   with its own `poolport`, DigiByte Core RPC creds, **its own** `pooldonationaddress`
   (own treasury) and `poolpayouts=1`, then `setup-caddy.ps1 -Domain pool-b.digistamp.co`.
2. **Generate one shared token** (any long random string), e.g. in PowerShell:
   `[Convert]::ToBase64String((1..32|%{Get-Random -Max 256}))`.
3. **Add the peer lines to BOTH pools' `pool.cfg`** (each lists the *other*):
   - on pool A: `poolpeers=https://pool-b.digistamp.co`
   - on pool B: `poolpeers=https://pool-a.digistamp.co`
   - on both: `poolpeertoken=<the shared token>` and `poolpeerpayoutdedupe=1`.
4. **Update Caddy on BOTH boxes so it proxies `/peer/*`.** The peer API is served
   by the pool exe and reached over the public HTTPS URL, so Caddy must forward it.
   Re-run `setup-caddy.ps1 -Domain <that box's domain>` (regenerates the Caddyfile
   with the `/peer/*` route and reloads), or edit the Caddyfile's `@api` line to add
   `/peer/*` and restart the `DigiStampCaddy` task. **A pool on an older Caddyfile
   will answer `/peer/*` with a 404/HTML page and the link won't work** - the test
   below catches this.
5. **Restart both pool exes** (`start-digistamp.ps1`) so they pick up `poolpeers`.
6. **Test the link** on each box (`update-pool.ps1` drops this script next to the
   others):
   ```powershell
   powershell -ExecutionPolicy Bypass -File C:\DigiAssetWindows\pool\deploy\verify-peers.ps1
   ```
   It checks the local `/peer/*` API, token gating, each peer's public HTTPS
   endpoint (incl. that its Caddy proxies `/peer/*` and the token matches), the
   merged `network` view, and permanent-list convergence. Green = the pools are
   aware of each other. A fresh pair may show "still converging" until the first
   ~15-min sync completes.
7. **Point nodes + fund each treasury.** Point some nodes' `psp2server` at pool A,
   some at pool B, and fund each pool's own `pooldonationaddress`. Each pool pays
   its own nodes; the dedup stops an operator served by both from being paid twice.

Quick manual smoke test from anywhere:
`curl.exe "https://pool-b.digistamp.co/peer/status?token=<token>"` should return
JSON; a wrong/missing token returns `403`.

### Automatic discovery (pools finding each other on the network)

You don't have to hand-configure every peer. Pools **auto-discover** each other via
a seed + gossip, so anyone who downloads and runs a pool on any domain joins the
network automatically:

```ini
# THIS pool's own public URL (so it can announce itself). setup-caddy.ps1 writes
# this for you from -Domain. Without it, this pool still discovers others but
# isn't listed by them.
poolpublicurl=https://your-domain.com
# Bootstrap seed pool (defaults to the flagship). Empty = discovery off.
poolseed=https://pool.digistamp.co
```

On startup a pool announces itself to the seed and pulls each known pool's
`GET /peer/list`, then gossips outward until it has the **whole directory**. The
combined network shows up in `stats.json` under `network.totalPools` +
`network.directory`, and every pool's nodes appear on one world map.

**Discovery is DISPLAY-ONLY and deliberately untrusted.** A discovered pool
appears in the directory/map, but is **never** used to mirror your permanent list
or to skip your payouts - a malicious pool could otherwise poison your list or
suppress your operators' pay. Those tight collaborations stay gated to the pools
you explicitly trust (the `poolpeers` + `poolpeertoken` setup above). So: **open
discovery for the network view; explicit peers for shared list + payout dedup.**

The discovery endpoints (`GET /peer/list`, `POST /peer/announce`) are open (no
token) and ride over the same Caddy HTTPS front end (`/peer/*` is already
proxied). `verify-peers.ps1` reports the directory it has learned. An announced
URL must be a public `http(s)` host (no loopback or LAN addresses); it is queued
(`202`) and probed on the next discovery cycle (up to 10 minutes), then listed
only if it answers `/pool/stats.json` as a pool.

#### On-chain discovery (no seed needed)

The seed is a small convenience, not a dependency: pools also find each other
**directly on the DigiByte blockchain**. With `poolonchain=1` (default), a pool
**announces its URL in an `OP_RETURN`** transaction (at most weekly, tiny fee)
and **scans new blocks** for other pools' announcements — so a brand-new pool is
discovered even if it never talks to the seed. It's still display-only: an
announced URL is only listed after its `/pool/stats.json` validates.

```ini
poolonchain=1   # 0 = don't announce/scan on-chain (e.g. to avoid the tx fee)
```

Announcing spends a tiny fee from the pool wallet (and uses `poolwalletpassphrase`
to unlock it if encrypted); if the wallet is empty or locked it simply skips and
retries next cycle — discovery still works via receiving others' announcements
and the seed. Scanning is read-only and starts from the current tip, so pools
converge within a week (re-announce cadence) with no chain back-scan. This is the
fully-decentralized path: even with no seed reachable, the network re-forms from
the chain.

**Verify the on-chain path without the weekly wait** — on the pool box, force one
announcement now and get the txid back:

```powershell
C:\DigiAssetWindows\pool\deploy\verify-peers.ps1 -TestAnnounce
```

It returns the txid on success, or the exact failing step (e.g. "fundrawtransaction
failed — wallet empty", "sign failed — set poolwalletpassphrase") so you know what
to fix. Requires `poolpeertoken` set (it gates this fee-spending call).

## Router / firewall

Your pool server hosts the same way a node does, plus the website:

| Port | Where | For |
|---|---|---|
| **80 + 443** TCP | router → this box | HTTPS website + Let's Encrypt (Caddy) |
| **4001** TCP+UDP | router → this box | IPFS hosting + node verification |
| **12024** TCP | router → this box | DigiByte P2P (recommended) |
| 5001 / 14022 / 8090 / 14028 | **local only** | never forward — IPFS API, RPC, web UI, pool HTTP (Caddy proxies it) |

The node installer already opened 4001/12024 on the local Windows firewall;
`setup-caddy.ps1` opens 80/443. You still forward them on your **router**.
