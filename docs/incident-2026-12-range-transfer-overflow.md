# Incident, December 2026: range transfers that created asset units

**Status:** fixed in DigiAsset for Windows `0.3.3-win.159`, and in DigiAsset Core (`development`) through private
security advisory GHSA-4j46-hmc6-g4qf.
**Who needs to act:** everyone who runs a DigiAsset node, and every site or app that shows or trades asset balances.

## In one paragraph

A DigiAsset transfer can send the same amount to a range of outputs ("send X units to each of outputs 0 to 1025").
The node worked out the total as *number of outputs × amount* in 64-bit arithmetic, and a total that is too large
silently wrapped around to a small number. Around 22 December 2026 someone used that four times: each transaction
paid **2** units in and had the node credit **1,026** outputs with **17,979,282,722,913,793** units each. Every
DigiAsset node, ours and upstream's, accepted those units as real. Version win.159 treats such a transfer as invalid
(like any other broken transfer) and, on the first start, re-reads the affected blocks so the fake units disappear.

## What happened

| Block | Transaction | Asset |
|---|---|---|
| 24,782,330 | `3b57f6bd430be307a6ceec5f20b4ea23ab5ef7e7f657c232a35b63c674372214` | one of the four below |
| 24,782,421 | `974073951c77f63d846dca37f6c9f1e7818237527c94fbf8d968ebd695931a2a` | one of the four below |
| 24,782,544 | `a58f2e994b1749963d7e5e58713ff80ee652e6b14414690df1221b6543a7734c` | one of the four below |
| 24,782,708 | `03df06a97170dd9c19fbef88bd6737a5d480801a615dc4d0ffd4bcd1f3a49ac3` | one of the four below |

The four assets, with the total units every node showed as held before and after the fix (measured on our
snapshot node):

| Asset | Before the fix | After the fix | Holders before → after |
|---|---|---|---|
| `La6ChqjmkfymGbEGoga85Gfb3Rwh62RE14rLbr` | 9,187,413,471,408,948,242 | 19 | 502 → 1 |
| `La5hRP2jBxTyjTSj1FBVWKwGS6VH5JWR22tGDb` | 9,187,413,471,408,948,223 | 17,979,282,722,913,793 | 511 → 1 |
| `La3cy4DFrf4q6WiPrDRU4zpj6YWTjy1hiuLtSt` | 18,446,744,073,709,561,614 | 9,996 | 1,036 → 10 |
| `La5sxpCsyJx6CiJfq4F3ioGZDtSMHNF4BofNQN` | 18,446,744,073,709,551,618 | 17,979,282,722,913,793 | not recorded |

Why the numbers look like that: 1,026 × 17,979,282,722,913,793 = 18,446,744,073,709,551,618, which is 2⁶⁴ + 2.
In 64-bit arithmetic that is **2**. So the node took 2 units from the sender and handed out 1,026 × the amount. The
"before" totals above are larger than any real holding can be.

**Found by:** DigiStamp's daily marketplace audit, on 23 December 2026, when units of these assets reached its
marketplace. **Scope:** a scan of every block from 0 to 24,789,336 found exactly these four transactions and none
earlier. (It also found one unrelated transfer at block 24,354,200 whose single amount overflows; that one asks for
more than its input holds, so it was already invalid and created nothing.)

## The fix

- **The rule.** `src/SafeMath.h` checks the multiplication. A range transfer whose total does not fit in 64 bits is
  an invalid transfer: nothing is credited to the outputs and the units stay with the sender, as for every other
  invalid transfer. (win.159 also refused a sum of one asset on one output past 2^64; win.160 adds it exactly
  as DigiAsset Core does, so every node agrees. No output has ever been near that: all issuances on the chain add
  up to 0.24% of 2^64.)
- **Every height.** The rule applies to all blocks, not from a future block, because only the old, wrong reading
  ever gave these outputs any units. A transfer that never overflowed reads exactly as before, so nothing else
  in history changes. Our before/after measurement of all 5,979 assets confirms it.
- **The repair.** On the first start of win.159, a node that has indexed past block 24,782,330 rewinds to just
  below it once and reads those blocks again with the fix (`ChainAnalyzer::phaseRangeOverflowRepair`). It records
  that it is done (`rangeOverflowRepairFrom` in the database) only after the rewind worked; if it fails it tries
  again on the next start. `rangeoverflowrepairfrom=<height>` in `config.cfg` runs it again from a lower block, and
  `rangeoverflowrepairfrom=0` turns it off.
- **Pruned nodes.** A node that has thrown away history above 24,782,330 (the default `pruneage` keeps about 5,760
  blocks) cannot rewind that far. It does **not** rewind; it logs a CRITICAL message on every start telling you to
  resync, and keeps running.
- **Tests.** `tests/RangeTransferOverflowTest.cpp` decodes the exact on-chain amount bytes (`ff e0 0f f8 03 fe 01`
  = 17,979,282,722,913,793), shows the old arithmetic wrapped to 2, and that the total is now refused while
  ordinary totals are unchanged.

## What to do

**If you run a node**
1. Update to win.159. Nodes with automatic maintenance get it within about 6 hours of the release becoming
   "latest"; or run `update-binaries.ps1`.
2. Look at the log after the first start:
   - `Re-reading blocks from 24782330 to …` means your node is repairing itself. Wait for "Fully Synced". On the
     snapshot node this took 31 seconds.
   - A CRITICAL message that mentions a resync means your node is pruned. Resync it from scratch, or restore a
     snapshot made with win.159 or later. **From win.161 the maintenance task does this by itself** (unless you
     answered No at install): it replaces `chain.db` from the published snapshot and keeps the old one as
     `chain.db.pre-resync`.
3. From win.161 the node shows the result itself: the dashboard's **Asset fix** line, the web console's
   "Asset fix: range-transfer overflow" card (with the four assets' totals), and `rangeOverflowFix` in
   `/api/status.json`. "repaired" means its records are correct; "NEEDS RESYNC" means they still hold the fake units.
4. Nodes installed before win.157 may run a maintenance script (setup 2.39 to 2.47) that could never update itself,
   so the win.161 automatic restore never reached them. **From win.162 the node fixes that by itself:** it updates
   `setup-digiasset.ps1` from the signed release, and the next maintenance run does the restore. Only if it can't,
   the dashboard shows a red **Maintenance:** row; see [NODE-SETUP.md](../NODE-SETUP.md#troubleshooting).
5. Run win.160 or later before block 24,900,000 (about 11 January 2027), when the asset safety rules shared with
   DigiAsset Core start; see [asset-rules-and-burns.md](asset-rules-and-burns.md).

**If you run a site, wallet or marketplace that reads asset balances**
- Until your node runs win.159 and has repaired (or resynced), it still shows the fake units. Suspend the four
  assets above until then.
- Look back from block 24,782,330 for listings, sales, deposits or payouts involving them.
- A useful standing check: an asset whose holders together hold more than was ever issued, or more than
  18,446,744,073,709,551,615 units, is impossible and should raise an alarm.

## How it was checked before release

On the snapshot node (synced, unpruned), a test script measured every asset's total holdings and the 4,104 sprayed
outputs, installed the fixed build, let it repair, and measured again:

- The repair re-read blocks 24,782,330 to 24,792,792 in 31 seconds.
- The four assets above dropped to the figures in the table.
- None of the 3,059 sprayed outputs that are still unspent holds any units.
- None of the other 5,975 assets changed. A transfer never changes an asset's total, so any other change would have
  meant the fix altered something it shouldn't.

## Timeline (2026)

| Date | |
|---|---|
| about 22 Dec | The four transactions, blocks 24,782,330 to 24,782,708. |
| 23 Dec | DigiStamp's audit flags the units. Cause found, fix written, whole chain scanned, private report to DigiAsset Core's maintainer (mctrivia) updated. |
| 24 Dec | Fixed build tested on the snapshot node (all checks above passed). win.159 released. Fix merged into DigiAsset Core `development` with Matthew Cornelisse's agreement. The same day he handed maintenance of DigiAsset Core to chopperbriano and RenzoDD. |

## Credit and upstream

DigiAsset Core was created by Matthew Cornelisse (mctrivia) and is now maintained by chopperbriano and RenzoDD;
this port follows it. The same flaw was in DigiAsset Core, and the fix there is the same rule and repair. Security
advisory GHSA-4j46-hmc6-g4qf is merged into DigiAsset Core's `development` branch (`355b8c8`); its publication is
pending.
