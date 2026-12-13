# Historical DigiAsset corpus v1 (offline fixture)

Used by `tests/HistoricalCorpusTest.cpp`, which is part of `Unit_Tests_run` and needs no DigiByte Core, IPFS or network.

Built by DigiScript Phase 02.1 `experiments/phase021/build_historical_corpus.py` on 2026-12-13 (UTC). Schema: `dsasset-historical-corpus/1`.

## Contents

The corpus has 104 transactions (88 `T`, 8 `K` and 8 `E` rows), all from DigiByte mainnet.

| Category (from the baseline row) | Records |
|---|---|
| ISSUANCE | 8 |
| ISSUANCE_OF_REFERENCED_ASSET (issuances needed as context for the other rows) | 26 |
| TRANSFER | 8 |
| MANY_INPUTS_OUTPUTS | 8 |
| MULTI_ASSET_OUTPUT | 8 |
| NON_ASSET_PAYLOAD | 8 |
| BURN | 6 (+2 that are also unintentional burns) |
| UNINTENTIONAL_BURN | 6 (+2) |
| LARGE_COUNT | 5 (all such rows in the baseline) |
| LARGE_DGB_VALUE | 3 (all such rows in the baseline) |
| KYC (`K` rows) | 8 |
| EXCHANGE_RATE (`E` rows) | 8 |

Sampling: seed 20261212, up to 8 per category. The counts in the whole baseline are recorded in `provenance.sampling`.

## Provenance and what was verified

- **Expected values (historical baseline).** These come from the original DigiAsset_Core decoder's own test fixture, `assetTest.csv` (upstream `tests/DigiAssetTransactionTest.cpp`, IPFS CID `QmNPyr5tkm48cUu5iMbReiM8GN8AW6PRpzUztPFadaxC8j`).
  - The file was fetched as a CAR and verified with `car_verify.py`: every block was hashed and the root equals the CID.
  - The file is 60,400,486 bytes with sha256 `62052ab48d16620e40022528148706d1522afe4b7855be6c89e770b818d48954`.
- **Raw bytes.** Fetched from `digiexplorer.info`. For each one, the double SHA-256 of the non-witness serialization equals the txid.
- **Heights.** Taken from `digiexplorer.info` and `chainz.cryptoid.info`; both equal the baseline height.
- **Addresses.** Derived from the script bytes with mainnet parameters (P2PKH 30, P2SH 63, hrp `dgb`) and cross-checked against the explorer.

## Representations

- **`modern`:** the Core v8+/v9 singular `address`, derived from the bytes.
- **`legacy`:** labelled **LEGACY_TRANSPORT_SHIM**. These are Core v7 plural `addresses` plus `reqSigs`, derived from the bytes. They were **not** captured from a v7 node. The original DigiAsset_Core reads only this plural shape, so this is the transport shim it would need. The original DigiAsset_Core was **not** run against this corpus.

## Not verified

- There is no block inclusion proof, because no headers chain is available offline. Heights are attested by two sources only.
- Input prevout addresses and values come from one explorer. They are used only as issuance replay context.

## How the test uses it

Each record is decoded by this tree's decoder through `DigiByteTransaction::decodeCandidate`, once per representation, and compared with the baseline:
- the seven classification flags
- every output's DGB atoms
- every output's asset ids and counts, in order

Input context comes from the baseline's own input values. Asset properties come from the decoded issuance records in this corpus. A record whose context cannot be built offline is reported `NOT_EXERCISED` with its reason and is never counted as a pass.

Asset indexes in the baseline are database row numbers and are not compared. An input read from chain.db always carries a node-local asset index, but `decodeCandidate` never writes the issuance it decodes. The test therefore gives each asset template a distinct non-zero index. Without one, the decoder threw `exceptionUnknownAssetIndex` on 9 records (implicit leftovers and rule-bearing inputs). That was a fixture defect, not a decoder divergence.

## Result

At c086047: 104 PASS, 0 MISMATCH, 0 NOT_EXERCISED, for both representations.

This covers only the 104 sampled records. It is **not** a claim about the whole mainnet history.

`K` and `E` rows are checked only for their non-asset classification. KYC verification and exchange-rate lookups are **not** exercised, and rule evaluation uses only the offline context described above.
