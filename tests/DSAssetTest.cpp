//
// DSIP-0001 (DigiScript asset API) unit tests: network profiles, exact raw transaction parsing,
// the context-injected decoder entry point and its diagnostics, the committed anchor, the DB
// identity binding and the read-only snapshot.  No DigiByte Core, wallet or IPFS needed.
//

#include "AssetWallet.h"
#include "BitIO.h"
#include "DSAsset/Api.h"
#include "DSAsset/Checked.h"
#include "DSAsset/ExactJson.h"
#include "DSAsset/NetworkProfile.h"
#include "DSAsset/RawTx.h"
#include "DSAsset/Snapshot.h"
#include "Database.h"
#include "DigiAsset.h"
#include "DigiByteCore.h"
#include "DigiByteTransaction.h"
#include "gtest/gtest.h"

#include <cmath>
#include <cstdio>
#include <jsoncpp/json/reader.h>
#include <limits>
#include <string>

using namespace std;

/*
 * ---------- network profiles ----------
 */
TEST(DSAssetProfile, mainnetKeepsHistoricalThresholdAndApiOff) {
    DSAsset::NetworkProfile p = DSAsset::resolveProfile("main", DSAsset::MAINNET_GENESIS);
    EXPECT_EQ(p.name, "mainnet");
    EXPECT_EQ(p.assetStartHeight, 8432316u);
    EXPECT_FALSE(p.apiSupported);
}

TEST(DSAssetProfile, regtestIndexesFromGenesis) {
    DSAsset::NetworkProfile p = DSAsset::resolveProfile("regtest", DSAsset::REGTEST_GENESIS);
    EXPECT_EQ(p.name, "regtest");
    EXPECT_EQ(p.assetStartHeight, 0u);
    EXPECT_TRUE(p.apiSupported);
}

TEST(DSAssetProfile, chainNameAloneIsNotEnough) {
    //a chain string with the wrong genesis, or a genesis with the wrong chain string, is not a profile
    for (const auto& pr: vector<pair<string, string>>{{"regtest", DSAsset::MAINNET_GENESIS},
                                                      {"main", DSAsset::REGTEST_GENESIS},
                                                      {"test", DSAsset::REGTEST_GENESIS},
                                                      {"regtest", string(64, '0')},
                                                      {"", ""}}) {
        DSAsset::NetworkProfile p = DSAsset::resolveProfile(pr.first, pr.second);
        EXPECT_EQ(p.name, "unsupported") << pr.first;
        EXPECT_EQ(p.assetStartHeight, 8432316u) << pr.first; //unidentified chains keep historical behaviour
        EXPECT_FALSE(p.apiSupported) << pr.first;
    }
}

TEST(DSAssetProfile, defaultActiveProfileIsHistorical) {
    //before main() resolves a profile (unit tests, tools) the analyzer threshold is unchanged
    DSAsset::NetworkProfile saved = DSAsset::activeProfile();
    DSAsset::setActiveProfile(DSAsset::NetworkProfile{});
    EXPECT_EQ(DSAsset::activeAssetStartHeight(), 8432316u);
    DSAsset::setActiveProfile(DSAsset::resolveProfile("regtest", DSAsset::REGTEST_GENESIS));
    EXPECT_EQ(DSAsset::activeAssetStartHeight(), 0u);
    DSAsset::setActiveProfile(saved);
}

/*
 * ---------- raw transaction parser ----------
 */
namespace {
    //Bitcoin's genesis coinbase: a well known legacy transaction with a well known txid
    const string GENESIS_COINBASE =
            "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff4d04ffff001d0104455468652054696d"
            "65732030332f4a616e2f32303039204368616e63656c6c6f72206f6e206272696e6b206f66207365636f6e64206261696c6f757420666f722062"
            "616e6b73ffffffff0100f2052a01000000434104678afdb0fe5548271967f1a67130b7105cd6a828e03909a67962e0ea1f61deb649f6bc3f4cef"
            "38c4f35504e51ec112de5c384df7ba0b8d578a4c702b6bf11d5fac00000000";
    const string GENESIS_COINBASE_TXID = "4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b";
} // namespace

TEST(DSAssetRawTx, legacyTransactionExact) {
    DSAsset::RawTx tx = DSAsset::parseRawTransaction(GENESIS_COINBASE, 100000);
    EXPECT_EQ(tx.txid, GENESIS_COINBASE_TXID);
    EXPECT_EQ(tx.version, 1);
    EXPECT_FALSE(tx.hasWitness);
    ASSERT_EQ(tx.vin.size(), 1u);
    EXPECT_EQ(tx.vin[0].prevTxid, string(64, '0'));
    EXPECT_EQ(tx.vin[0].prevVout, 0xffffffffu);
    ASSERT_EQ(tx.vout.size(), 1u);
    EXPECT_EQ(tx.vout[0].atoms, 5000000000ull); //exact integer, never via a double
}

TEST(DSAssetRawTx, witnessSerializationKeepsLegacyTxid) {
    //same transaction with a segwit marker/flag and one witness item: txid must not change
    string body = GENESIS_COINBASE.substr(8, GENESIS_COINBASE.size() - 16); //strip version and locktime
    string witness = "01" "02" "abcd";
    string segwit = GENESIS_COINBASE.substr(0, 8) + "0001" + body + witness + "00000000";
    DSAsset::RawTx tx = DSAsset::parseRawTransaction(segwit, 100000);
    EXPECT_TRUE(tx.hasWitness);
    EXPECT_EQ(tx.txid, GENESIS_COINBASE_TXID);
    ASSERT_EQ(tx.vin[0].witness.size(), 1u);
    EXPECT_EQ(tx.vin[0].witness[0], "abcd");
}

TEST(DSAssetRawTx, wtxidCommitsToWitnessTxidDoesNot) {
    //REV-18: a Phase 03 regtest transfer (two P2WPKH inputs).  Expected values computed
    //independently (Python hashlib over the same bytes).
    const string signedTx =
        "020000000001029ef16a85e6a35668647231f3da253a1a8704b134d124e1bee729ce894792b90b0000000000ffffffff8f9d23391b960a80609a0e9a"
        "1d17bda1927e6574914fb97113bbe0c16870b4520000000000ffffffff04102700000000000016001468c2f7f8f374f028cd88f98a66202f1be8b0df"
        "a11027000000000000160014db136711aba8f3cc30c85a0a320f41f6d2eb2408c0326e618c0600001600144333ac9722ac7454e4d33a40c6f539742a"
        "d63d5700000000000000000b6a0944410315001e01207102463043021f0dcba729584d74c58aedd37e0738342a748545de1db315bd433be3f131668c"
        "022059630910b45612cd47cb4b1290c6266d1d5f82f7dde418f2c0acc6b5c1d4239801210329aa7e54a71d3fed18426eb0fdb7d837cb40e631b66cec"
        "15831527290850449d0247304402205996e3063aed1e080f80802e2b7222434ad6781d23aed3171cb4de341d6fc89e022004bd5e40027248d737f7af"
        "4d3f1d4d99025846e79b11f0076b77af33c47dbdb40121039c59b6572fd66083c913361e365b28a4057315e29d307fe477623c75ac54ade200000000";
    DSAsset::RawTx tx = DSAsset::parseRawTransaction(signedTx, 100000);
    EXPECT_EQ(tx.txid, "71e6f9185eef8076dc6695b9e4da557c5be064c20a5641cfdcd9ea8b909daa09");
    EXPECT_EQ(tx.wtxid, "982f8187edda663ff43eaa6804a0f13772cd79f23967a58cf4a73e71c0ee55b1");
    //change one witness byte (the last byte of the second input's public key): same txid, other wtxid
    string mutated = signedTx;
    size_t at = mutated.size() - 8 - 2;
    mutated[at] = (mutated[at] == '0') ? '1' : '0';
    DSAsset::RawTx m = DSAsset::parseRawTransaction(mutated, 100000);
    EXPECT_EQ(m.txid, tx.txid);
    EXPECT_NE(m.wtxid, tx.wtxid);
    //without witness data the two identities coincide
    DSAsset::RawTx legacy = DSAsset::parseRawTransaction(GENESIS_COINBASE, 100000);
    EXPECT_EQ(legacy.wtxid, legacy.txid);
}

TEST(DSAssetRawTx, rejectsMalformed) {
    EXPECT_THROW(DSAsset::parseRawTransaction("", 100000), DSAsset::RawTxError);
    EXPECT_THROW(DSAsset::parseRawTransaction("0", 100000), DSAsset::RawTxError);
    EXPECT_THROW(DSAsset::parseRawTransaction(GENESIS_COINBASE + "00", 100000), DSAsset::RawTxError);        //trailing
    EXPECT_THROW(DSAsset::parseRawTransaction(GENESIS_COINBASE.substr(0, 100), 100000), DSAsset::RawTxError); //truncated
    string upper = GENESIS_COINBASE;
    upper[10] = 'A';
    EXPECT_THROW(DSAsset::parseRawTransaction(upper, 100000), DSAsset::RawTxError);                         //uppercase
    EXPECT_THROW(DSAsset::parseRawTransaction(GENESIS_COINBASE, 10), DSAsset::RawTxError);                  //size limit
    //non-canonical compact size: 1 input encoded as fd0100
    string nonCanonical = GENESIS_COINBASE.substr(0, 8) + "fd0100" + GENESIS_COINBASE.substr(10);
    EXPECT_THROW(DSAsset::parseRawTransaction(nonCanonical, 100000), DSAsset::RawTxError);
    //witness flag with no witness data
    string body = GENESIS_COINBASE.substr(8, GENESIS_COINBASE.size() - 16);
    EXPECT_THROW(DSAsset::parseRawTransaction(GENESIS_COINBASE.substr(0, 8) + "0001" + body + "00" + "00000000", 100000),
                 DSAsset::RawTxError);
}

/*
 * ---------- decoder candidate entry point ----------
 */
namespace {
    const string IN_TXID = string(62, 'a') + "01";

    DigiAsset makeAsset(uint64_t assetIndex, uint64_t count) {
        DigiAsset asset("", count, 0, true, DigiAsset::AGGREGABLE);
        asset.setAssetIndex(assetIndex);
        return asset;
    }

    AssetUTXO makeInput(uint16_t vout, const vector<DigiAsset>& assets) {
        AssetUTXO utxo;
        utxo.txid = IN_TXID;
        utxo.vout = vout;
        utxo.address = "dgbrt1qsender";
        utxo.digibyte = 10000;
        utxo.assets = assets;
        return utxo;
    }

    vout_t addressOutput(unsigned int n, const string& address, uint64_t atoms) {
        vout_t o;
        o.n = n;
        o.valueS = atoms;
        o.value = atoms / 1e8;
        o.scriptPubKey.type = "witness_v0_keyhash";
        o.scriptPubKey.hex = "0014" + string(40, '1');
        o.scriptPubKey.addresses.push_back(address);
        return o;
    }

    vout_t opReturn(unsigned int n, const string& payloadHex) {
        vout_t o;
        o.n = n;
        o.valueS = 0;
        o.value = 0;
        o.scriptPubKey.type = "nulldata";
        char len[3];
        snprintf(len, sizeof(len), "%02x", static_cast<unsigned int>(payloadHex.size() / 2));
        o.scriptPubKey.hex = "6a" + string(len) + payloadHex;
        return o;
    }

    getrawtransaction_t candidate(const vector<AssetUTXO>& inputs, const vector<vout_t>& outputs) {
        getrawtransaction_t t;
        t.txid = string(62, 'c') + "01";
        t.version = 2;
        t.locktime = 0;
        for (const AssetUTXO& in: inputs) {
            vin_t v;
            v.txid = in.txid;
            v.n = in.vout;
            t.vin.push_back(v);
        }
        t.vout = outputs;
        return t;
    }

    auto noWatch = [](const string&) { return false; };

    //builder payload: 100 units of asset 5 -> 30 to output 0, 70 to output 1
    string builderPayload() {
        DigiAsset asset = makeAsset(5, 100);
        DigiByteTransaction tx;
        tx.addInput(makeInput(0, {asset}));
        DigiAsset a = asset;
        a.setCount(30);
        DigiAsset b = asset;
        b.setCount(70);
        tx.addDigiAssetOutput("dgbrt1qrecipient", {a});
        tx.addDigiAssetOutput("dgbrt1qchange", {b});
        return tx.encodeAssetOpReturn();
    }
} // namespace

TEST(DSAssetDecoder, candidateTransferDecodesExactly) {
    vector<AssetUTXO> inputs = {makeInput(0, {makeAsset(5, 100)})};
    getrawtransaction_t t = candidate(inputs, {addressOutput(0, "dgbrt1qrecipient", 10000),
                                               addressOutput(1, "dgbrt1qchange", 10000),
                                               opReturn(2, builderPayload())});
    DigiByteTransaction rx = DigiByteTransaction::decodeCandidate(t, 200, 0, inputs, noWatch);
    EXPECT_TRUE(rx.isTransfer(false));
    EXPECT_FALSE(rx.isUnintentionalBurn());
    ASSERT_EQ(rx.getOutput(0).assets.size(), 1u);
    EXPECT_EQ(rx.getOutput(0).assets[0].getCount(), 30u);
    ASSERT_EQ(rx.getOutput(1).assets.size(), 1u);
    EXPECT_EQ(rx.getOutput(1).assets[0].getCount(), 70u);
    EXPECT_TRUE(rx.getOutput(2).assets.empty());
    const auto& d = rx.getDecodeDiagnostics();
    EXPECT_FALSE(d.transferFallback);
    EXPECT_FALSE(d.implicitLeftover);
    EXPECT_FALSE(d.ruleFailure);
    EXPECT_FALSE(d.ruleCheckSkipped);
    EXPECT_FALSE(d.assetDecodeException);
}

TEST(DSAssetDecoder, implicitLeftoverIsFlaggedAndHistoricalAllocationKept) {
    //input holds 150 but the payload names only 100: history sends the 50 to the last output.
    //Here the last output is the OP_RETURN, so history records it as an unintentional burn.
    vector<AssetUTXO> inputs = {makeInput(0, {makeAsset(5, 150)})};
    getrawtransaction_t t = candidate(inputs, {addressOutput(0, "dgbrt1qrecipient", 10000),
                                               addressOutput(1, "dgbrt1qchange", 10000),
                                               opReturn(2, builderPayload())});
    DigiByteTransaction rx = DigiByteTransaction::decodeCandidate(t, 200, 0, inputs, noWatch);
    EXPECT_TRUE(rx.getDecodeDiagnostics().implicitLeftover);
    EXPECT_TRUE(rx.isUnintentionalBurn());
    EXPECT_EQ(rx.getOutput(0).assets[0].getCount(), 30u);
    EXPECT_EQ(rx.getOutput(1).assets[0].getCount(), 70u);
}

TEST(DSAssetDecoder, failedInstructionIsFlaggedAsFallback) {
    //payload asks for 30 + 70 of an input that holds only 50: the instruction fails and history
    //moves everything to the last output
    vector<AssetUTXO> inputs = {makeInput(0, {makeAsset(5, 50)})};
    //OP_RETURN first so that the last output has an address and the fallback is visible.  vout n
    //must equal the position: decodeAssetTxHeader indexes vout[output.n]
    vector<vout_t> outs = {opReturn(0, builderPayload()), addressOutput(1, "dgbrt1qrecipient", 10000),
                           addressOutput(2, "dgbrt1qchange", 10000), addressOutput(3, "dgbrt1qlast", 10000)};
    getrawtransaction_t t = candidate(inputs, outs);
    DigiByteTransaction rx = DigiByteTransaction::decodeCandidate(t, 200, 0, inputs, noWatch);
    EXPECT_TRUE(rx.getDecodeDiagnostics().transferFallback);
    uint64_t total = 0;
    for (unsigned int i = 0; i < rx.getOutputCount(); i++) {
        for (const DigiAsset& a: rx.getOutput(i).assets) total += a.getCount();
    }
    EXPECT_EQ(total, 50u);
    ASSERT_EQ(rx.getOutput(3).assets.size(), 1u); //historical: all of it on the last output
    EXPECT_EQ(rx.getOutput(3).assets[0].getCount(), 50u);
}

TEST(DSAssetDecoder, inputContextMustMatchTransactionOrder) {
    vector<AssetUTXO> inputs = {makeInput(0, {makeAsset(5, 100)}), makeInput(1, {})};
    getrawtransaction_t t = candidate(inputs, {addressOutput(0, "dgbrt1qrecipient", 10000), opReturn(1, builderPayload())});
    vector<AssetUTXO> swapped = {inputs[1], inputs[0]};
    EXPECT_THROW(DigiByteTransaction::decodeCandidate(t, 200, 0, swapped, noWatch), DigiByteTransaction::exception);
    vector<AssetUTXO> missing = {inputs[0]};
    EXPECT_THROW(DigiByteTransaction::decodeCandidate(t, 200, 0, missing, noWatch), DigiByteTransaction::exception);
}

TEST(DSAssetDecoder, emptyAddressOutputBurnsAsHistory) {
    //an asset instruction aimed at an output with no address (Core JSON read without the singular
    //"address") is cleared by the decoder: the inspector must see that as a burn, not a transfer
    vector<AssetUTXO> inputs = {makeInput(0, {makeAsset(5, 100)})};
    vout_t noAddr = addressOutput(0, "x", 10000);
    noAddr.scriptPubKey.addresses.clear();
    getrawtransaction_t t = candidate(inputs, {noAddr, addressOutput(1, "dgbrt1qchange", 10000), opReturn(2, builderPayload())});
    DigiByteTransaction rx = DigiByteTransaction::decodeCandidate(t, 200, 0, inputs, noWatch);
    EXPECT_TRUE(rx.isUnintentionalBurn());
    EXPECT_TRUE(rx.getOutput(0).assets.empty());
}

/*
 * ---------- committed anchor, identity and snapshot ----------
 */
namespace {
    const string DS_DB = "../tests/testFiles/_dsasset_test.db";
    string blockHash(int n) {
        char buf[3];
        snprintf(buf, sizeof(buf), "%02x", n);
        return string(62, 'b') + buf;
    }
} // namespace

class DSAssetDatabase : public ::testing::Test {
protected:
    Database* db = nullptr;
    void wipe() {
        remove(DS_DB.c_str());
        remove((DS_DB + "-wal").c_str());
        remove((DS_DB + "-shm").c_str());
    }
    void SetUp() override {
        wipe();
        db = new Database(DS_DB);
        for (int h = 2; h <= 6; h++) db->insertBlock(h, blockHash(h), 1000 + h, 1, 1.0);
    }
    void TearDown() override {
        delete db;
        db = nullptr;
        wipe();
    }
    void commitBlock(unsigned int h) {
        db->startTransaction();
        db->dsSetCommittedAnchor(h, blockHash(static_cast<int>(h)));
        db->endTransaction();
    }
};

TEST_F(DSAssetDatabase, freshDatabaseHasNothingCommitted) {
    DSAsset::Snapshot s(DS_DB);
    DSAsset::Snapshot::Anchor a = s.anchor();
    EXPECT_FALSE(a.committed);
    EXPECT_EQ(a.generation, 0u);
}

TEST_F(DSAssetDatabase, anchorOnlyInsideTheBlockTransaction) {
    EXPECT_THROW(db->dsSetCommittedAnchor(5, blockHash(5)), std::logic_error);
}

TEST_F(DSAssetDatabase, blockBeingProcessedIsNotCommitted) {
    commitBlock(5);
    //the analyzer stores the NEXT header before processing it, outside the block transaction
    db->insertBlock(7, blockHash(7), 1007, 1, 1.0);
    //and is part way through processing it
    db->startTransaction();
    db->dsSetCommittedAnchor(6, blockHash(6));
    {
        DSAsset::Snapshot s(DS_DB);
        DSAsset::Snapshot::Anchor a = s.anchor();
        EXPECT_TRUE(a.committed);
        EXPECT_EQ(a.height, 5u);          //not 6 (uncommitted) and not 7 (header only)
        EXPECT_EQ(a.hash, blockHash(5));
        EXPECT_EQ(s.headerHeight(), 7u);  //getBlockHeight()-style answer is the in-progress header
    }
    db->endTransaction();
    DSAsset::Snapshot s(DS_DB);
    EXPECT_EQ(s.anchor().height, 6u);
}

TEST_F(DSAssetDatabase, snapshotIsStableWhileTheIndexerCommits) {
    commitBlock(5);
    DSAsset::Snapshot before(DS_DB);
    commitBlock(6);
    EXPECT_EQ(before.anchor().height, 5u); //same read transaction, same answer
    DSAsset::Snapshot after(DS_DB);
    EXPECT_EQ(after.anchor().height, 6u);
}

TEST_F(DSAssetDatabase, startupRepairAboveAnchorKeepsGeneration) {
    commitBlock(5);
    db->clearBlocksAboveHeight(6); //removes the uncommitted header's data only
    DSAsset::Snapshot s(DS_DB);
    DSAsset::Snapshot::Anchor a = s.anchor();
    EXPECT_EQ(a.height, 5u);
    EXPECT_EQ(a.generation, 0u);
    EXPECT_EQ(a.rewinds, 0u);
}

//P031-D02: the sync-error recovery keeps the newest block when the anchor names exactly it
TEST_F(DSAssetDatabase, committedAnchorIsReadBackForResume) {
    unsigned int h = 0;
    string hash;
    EXPECT_FALSE(db->dsGetCommittedAnchor(h, hash));      //nothing committed: the newest block is partial
    commitBlock(6);
    ASSERT_TRUE(db->dsGetCommittedAnchor(h, hash));
    EXPECT_EQ(h, 6u);
    EXPECT_EQ(hash, blockHash(6));
    EXPECT_EQ(db->getBlockHash(6), hash);                  //the comparison the recovery makes
    db->clearBlocksAboveHeight(6);                         //a partial block 6 would be discarded instead
    ASSERT_TRUE(db->dsGetCommittedAnchor(h, hash));
    EXPECT_EQ(h, 5u);
    EXPECT_EQ(hash, blockHash(5));
}

TEST_F(DSAssetDatabase, rewindMovesAnchorAndChangesGeneration) {
    commitBlock(6);
    db->clearBlocksAboveHeight(4); //phaseRewind: data at >= 4 deleted, block 4 to be reprocessed
    {
        DSAsset::Snapshot s(DS_DB);
        DSAsset::Snapshot::Anchor a = s.anchor();
        EXPECT_TRUE(a.committed);
        EXPECT_EQ(a.height, 3u);
        EXPECT_EQ(a.hash, blockHash(3));
        EXPECT_EQ(a.generation, 1u);
        EXPECT_EQ(a.rewinds, 1u);
    }
    //same height recommitted with a different block: generation stays distinct from before
    db->startTransaction();
    db->dsSetCommittedAnchor(6, string(64, 'e'));
    db->endTransaction();
    DSAsset::Snapshot s(DS_DB);
    EXPECT_EQ(s.anchor().height, 6u);
    EXPECT_EQ(s.anchor().generation, 1u);
}

TEST_F(DSAssetDatabase, rewindToNothingLeavesNothingCommitted) {
    commitBlock(2);
    db->clearBlocksAboveHeight(1);
    DSAsset::Snapshot s(DS_DB);
    EXPECT_FALSE(s.anchor().committed);
    EXPECT_EQ(s.anchor().generation, 1u);
}

TEST_F(DSAssetDatabase, resetVoidsTheAnchor) {
    commitBlock(5);
    db->reset();
    DSAsset::Snapshot s(DS_DB);
    EXPECT_FALSE(s.anchor().committed);
    EXPECT_EQ(s.anchor().generation, 1u);
}

TEST_F(DSAssetDatabase, identityBindsOnceAndRefusesOtherNetworks) {
    EXPECT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    EXPECT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    EXPECT_NE(db->dsBindIdentity("mainnet", DSAsset::MAINNET_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    EXPECT_NE(db->dsBindIdentity("regtest", string(64, '0'), DSAsset::DECODER_SEMANTICS, "c1"), "");
    DSAsset::Snapshot s(DS_DB);
    auto ident = s.identity();
    EXPECT_EQ(ident["profile"], "regtest");
    EXPECT_EQ(ident["genesis"], DSAsset::REGTEST_GENESIS);
    EXPECT_EQ(ident["boundAtHeight"], "6"); //bound after headers existed: coverage is not claimed
}

TEST_F(DSAssetDatabase, snapshotCannotWrite) {
    DSAsset::Snapshot s(DS_DB);
    //the snapshot has no write method; prove the connection itself is read-only
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open_v2(DS_DB.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    EXPECT_NE(sqlite3_exec(raw, "UPDATE dsanchor SET generation=99;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close_v2(raw);
    EXPECT_EQ(s.anchor().generation, 0u);
}

TEST_F(DSAssetDatabase, expiryNeverIsNotAnExpiry) {
    //regression (native run p2-daw-b): Database binds EXPIRE_NEVER as int64 -1; the snapshot read
    //every non-NULL value as an expiry and rejected rule-free assets as UNSUPPORTED_RULE
    uint64_t plain = db->addAsset(DigiAsset("", 100, 0, true, DigiAsset::AGGREGABLE));
    DigiAssetRules rules;
    rules.setExpiry(500);
    uint64_t expiring = db->addAsset(DigiAsset("", 30, 0, true, DigiAsset::AGGREGABLE, rules));
    ASSERT_NE(plain, expiring);
    DSAsset::Snapshot s(DS_DB);
    DSAsset::Snapshot::AssetRow a, b;
    ASSERT_TRUE(s.asset(plain, a));
    ASSERT_TRUE(s.asset(expiring, b));
    EXPECT_FALSE(a.hasExpires);
    EXPECT_TRUE(b.hasExpires);
}

/*
 * ---------- Phase 02.1: REV-05 checked arithmetic ----------
 */
TEST(DSAssetChecked, addSubMulNeverWrap) {
    using namespace DSAsset::checked;
    uint64_t out = 7;
    const uint64_t MAXU = std::numeric_limits<uint64_t>::max();
    EXPECT_TRUE(add(MAXU - 1, 1, out));
    EXPECT_EQ(out, MAXU);
    out = 7;
    EXPECT_FALSE(add(MAXU, 1, out));
    EXPECT_EQ(out, 7u); //untouched on failure
    EXPECT_FALSE(sub(1, 2, out));
    EXPECT_TRUE(sub(2, 2, out));
    EXPECT_EQ(out, 0u);
    EXPECT_FALSE(mul(1ULL << 32, 1ULL << 32, out));
    EXPECT_TRUE(mul(0, MAXU, out));
    EXPECT_EQ(out, 0u);
}

TEST(DSAssetChecked, aggregateOfValidOutputsCannotExceedMaxMoney) {
    //the native reproduction (p21-h-before-c): eight MAX_MONEY outputs plus one that wraps the
    //uint64 total back to a plausible value; each value alone is in range
    using namespace DSAsset::checked;
    const uint64_t wrapTo = 7199999799808ULL;
    const uint64_t ninth = 1646751273709351424ULL;
    uint64_t wrapped = 0;
    for (int i = 0; i < 8; i++) wrapped += MAX_MONEY;
    wrapped += ninth;
    ASSERT_EQ(wrapped, wrapTo); //what the Phase 02 unchecked sum computed
    uint64_t total = 0;
    bool ok = true;
    for (int i = 0; i < 8 && ok; i++) ok = addMoney(total, MAX_MONEY, total);
    EXPECT_FALSE(ok); //the second MAX_MONEY already leaves the monetary range
    EXPECT_TRUE(moneyRange(ninth));
    EXPECT_TRUE(addMoney(MAX_MONEY - 1, 1, total));
    EXPECT_FALSE(addMoney(MAX_MONEY, 1, total));
    EXPECT_FALSE(addMoney(MAX_MONEY + 1, 0, total));
}

TEST(DSAssetChecked, negativeDatabaseValuesAreRefused) {
    uint64_t out = 9;
    EXPECT_FALSE(DSAsset::checked::nonNegative(-1, out));
    EXPECT_EQ(out, 9u);
    EXPECT_TRUE(DSAsset::checked::nonNegative(0, out));
    EXPECT_EQ(out, 0u);
}

/*
 * ---------- Phase 02.1: REV-09 exact amounts ----------
 */
TEST(DSAssetExactAmount, decimalParsing) {
    using DSAsset::checked::parseDecimalAtoms;
    uint64_t a = 0;
    EXPECT_TRUE(parseDecimalAtoms("0.00000001", a));
    EXPECT_EQ(a, 1u);
    EXPECT_TRUE(parseDecimalAtoms("0", a));
    EXPECT_EQ(a, 0u);
    EXPECT_TRUE(parseDecimalAtoms("1.5", a));
    EXPECT_EQ(a, 150000000u);
    EXPECT_TRUE(parseDecimalAtoms("21000000000.00000000", a));
    EXPECT_EQ(a, DSAsset::checked::MAX_MONEY);
    EXPECT_TRUE(parseDecimalAtoms("90071992.54740993", a)); //2^53 + 1 atoms
    EXPECT_EQ(a, 9007199254740993ULL);
    for (const char* bad: {"", "-1", "+1", "1e8", "1E8", ".5", "5.", " 1", "1 ", "0x10", "1.000000001" /*sub-atom*/,
                           "0.000000000" /*nine digits, even zeros*/, "21000000000.00000001" /*MAX_MONEY+1*/,
                           "184467440737.09551616" /*2^64 atoms*/, "99999999999999999999999", "1..0", "1,0", "NaN", "Infinity"}) {
        EXPECT_FALSE(parseDecimalAtoms(bad, a)) << bad;
    }
}

TEST(DSAssetExactAmount, oneAtomDiscrepancyInvisibleToTheOldDoubleCheck) {
    //Phase 02 jsonAmountEquals: llround(asDouble * 1e8).  Above 2^53 atoms neighbouring values
    //collapse, so Core reporting one atom more than the bytes passed the check.
    auto legacy = [](double d, uint64_t atoms) { return static_cast<uint64_t>(std::llround(d * 100000000.0)) == atoms; };
    Json::Value v;
    Json::Reader r;
    ASSERT_TRUE(r.parse("[90071992.54740993]", v));
    //Core prints 9007199254740993 atoms; bytes holding 9007199254740994 passed the old check
    EXPECT_TRUE(legacy(v[0].asDouble(), 9007199254740994ULL));
    uint64_t exact = 0;
    ASSERT_TRUE(DSAsset::checked::parseDecimalAtoms("90071992.54740993", exact));
    EXPECT_EQ(exact, 9007199254740993ULL);
    EXPECT_NE(exact, 9007199254740994ULL);
    //near 2^60 atoms two decimal strings one atom apart are the same double
    Json::Value w;
    ASSERT_TRUE(r.parse("[11529215046.68467969, 11529215046.68467968]", w));
    EXPECT_EQ(w[0].asDouble(), w[1].asDouble());
    uint64_t e1 = 0, e2 = 0;
    ASSERT_TRUE(DSAsset::checked::parseDecimalAtoms("11529215046.68467969", e1));
    ASSERT_TRUE(DSAsset::checked::parseDecimalAtoms("11529215046.68467968", e2));
    EXPECT_EQ(e1, e2 + 1);
}

TEST(DSAssetExactAmount, exactJsonKeepsLiterals) {
    DSAsset::ExactJson j = DSAsset::parseExactJson(R"({"result":{"value":90071992.54740993,"vout":[{"value":0.00010000,"n":0}]},"error":null,"id":1})");
    const DSAsset::ExactJson* res = j.get("result");
    ASSERT_NE(res, nullptr);
    ASSERT_NE(res->get("value"), nullptr);
    EXPECT_EQ(res->get("value")->text, "90071992.54740993");
    ASSERT_NE(res->get("vout"), nullptr);
    ASSERT_NE(res->get("vout")->at(0), nullptr);
    EXPECT_EQ(res->get("vout")->at(0)->get("value")->text, "0.00010000");
    EXPECT_EQ(res->get("vout")->at(1), nullptr);
    EXPECT_EQ(j.get("error")->kind, DSAsset::ExactJson::Kind::Null);
}

TEST(DSAssetExactAmount, exactJsonRejectsAmbiguousInput) {
    EXPECT_THROW(DSAsset::parseExactJson(R"({"value":1,"value":2})"), DSAsset::ExactJsonError);
    EXPECT_THROW(DSAsset::parseExactJson(R"({"value":1} {})"), DSAsset::ExactJsonError);
    EXPECT_THROW(DSAsset::parseExactJson(R"({"value":01})"), DSAsset::ExactJsonError);
    EXPECT_THROW(DSAsset::parseExactJson(R"({"value":1.})"), DSAsset::ExactJsonError);
    EXPECT_THROW(DSAsset::parseExactJson(std::string(100, '[') + std::string(100, ']')), DSAsset::ExactJsonError);
    EXPECT_THROW(DSAsset::parseExactJson(R"({"a":"unterminated})"), DSAsset::ExactJsonError);
}

/*
 * ---------- Phase 02.1: P02-D01 shared address normalization ----------
 */
namespace {
    Json::Value spk(const char* json) {
        Json::Value v;
        Json::Reader r;
        r.parse(json, v);
        return v;
    }
} // namespace

TEST(DSAssetAddresses, everyShapeNormalizes) {
    using Shape = DigiByteCore::AddressShape;
    std::vector<std::string> out;
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"address":"A"})"), out), Shape::SINGULAR);
    EXPECT_EQ(out, std::vector<std::string>({"A"}));
    out.clear();
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":["A"]})"), out), Shape::PLURAL);
    EXPECT_EQ(out, std::vector<std::string>({"A"}));
    out.clear();
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":["A"],"address":"A"})"), out), Shape::BOTH_CONSISTENT);
    EXPECT_EQ(out, std::vector<std::string>({"A"}));
    out.clear();
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":["A"],"address":"B"})"), out), Shape::CONFLICT);
    EXPECT_EQ(out, std::vector<std::string>({"A", "B"})); //historical union kept for the indexer
    out.clear();
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":["A","C"],"address":"A"})"), out), Shape::CONFLICT);
    out.clear();
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"type":"nulldata"})"), out), Shape::NONE);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"address":5})"), out), Shape::MALFORMED);
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":"A"})"), out), Shape::MALFORMED);
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"({"addresses":[1]})"), out), Shape::MALFORMED);
    EXPECT_EQ(DigiByteCore::normalizeScriptPubKeyAddresses(spk(R"("A")"), out), Shape::MALFORMED);
    EXPECT_TRUE(out.empty());
    //the long-standing getblock helper is the same normalizer
    std::vector<std::string> legacy;
    DigiByteCore::extractScriptPubKeyAddresses(spk(R"({"addresses":["A"],"address":"B"})"), legacy);
    EXPECT_EQ(legacy, std::vector<std::string>({"A", "B"}));
}

/*
 * ---------- Phase 02.1: REV-08 anchor identity ----------
 */
TEST(DSAssetAnchor, anchorIdCommitsToEveryField) {
    DSAsset::AnchorFields base{DSAsset::REGTEST_GENESIS, "10", string(64, 'a'), "3", string(32, '1'), DSAsset::SCHEMA_VERSION,
                               DSAsset::DECODER_SEMANTICS, "commitA", "commitA"};
    const std::string id = DSAsset::anchorId(base);
    EXPECT_EQ(id.size(), 64u);
    EXPECT_EQ(DSAsset::anchorId(base), id); //deterministic
    std::vector<std::string DSAsset::AnchorFields::*> fields = {
            &DSAsset::AnchorFields::networkGenesis, &DSAsset::AnchorFields::height, &DSAsset::AnchorFields::hash,
            &DSAsset::AnchorFields::generation, &DSAsset::AnchorFields::dbInstanceId, &DSAsset::AnchorFields::schemaVersion,
            &DSAsset::AnchorFields::decoderSemantics, &DSAsset::AnchorFields::decoderCommit, &DSAsset::AnchorFields::indexedDecoderCommits};
    for (auto f: fields) {
        DSAsset::AnchorFields changed = base;
        changed.*f += "x";
        EXPECT_NE(DSAsset::anchorId(changed), id);
    }
    //no field boundary ambiguity
    DSAsset::AnchorFields shifted = base;
    shifted.decoderCommit = "commitAc";
    shifted.indexedDecoderCommits = "ommitA";
    EXPECT_NE(DSAsset::anchorId(shifted), id);
}

TEST_F(DSAssetDatabase, identityV2RecordsInstanceSchemaAndDecoder) {
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    std::map<std::string, std::string> first;
    {
        DSAsset::Snapshot s(DS_DB);
        first = s.identity();
    }
    EXPECT_EQ(first["schema"], DSAsset::SCHEMA_VERSION);
    EXPECT_EQ(first["instance"].size(), 32u);
    EXPECT_TRUE(DSAsset::isLowerHex(first["instance"]));
    EXPECT_EQ(first["decoderSemantics"], DSAsset::DECODER_SEMANTICS);
    EXPECT_EQ(first["indexedDecoderCommits"], "c1");
    //a new binary indexing into the same database is recorded (the anchor changes)
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c2"), "");
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c2"), "");
    {
        DSAsset::Snapshot s(DS_DB);
        auto ident = s.identity();
        EXPECT_EQ(ident["indexedDecoderCommits"], "c1,c2");
        EXPECT_EQ(ident["instance"], first["instance"]); //same database instance
    }
    //reset wipes the index: a new instance
    db->reset();
    {
        DSAsset::Snapshot s(DS_DB);
        EXPECT_NE(s.identity()["instance"], first["instance"]);
        EXPECT_EQ(s.identity()["instance"].size(), 32u);
    }
}

TEST_F(DSAssetDatabase, rebuiltDatabaseIsANewInstance) {
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    std::string before;
    {
        DSAsset::Snapshot s(DS_DB);
        before = s.identity()["instance"];
    }
    TearDown();
    SetUp(); //delete chain.db and start again, as an operator rebuild does
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    DSAsset::Snapshot s(DS_DB);
    EXPECT_NE(s.identity()["instance"], before);
    EXPECT_EQ(s.anchor().generation, 0u); //generation alone could not tell the two apart
}

TEST_F(DSAssetDatabase, phase02SchemaIsUpgradedToUnknownDecoder) {
    //a database bound by the Phase 02 binary (schema dsip0001-1, no decoder record)
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(DS_DB.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "INSERT INTO dsidentity VALUES ('profile','regtest');"
                                "INSERT INTO dsidentity VALUES ('genesis','4598a0f2b823aaf9e77ee6d5e46f1edb824191dcd48b08437b7cec17e6ae6e26');"
                                "INSERT INTO dsidentity VALUES ('schema','dsip0001-1');"
                                "INSERT INTO dsidentity VALUES ('boundAtHeight','1');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);
    ASSERT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
    DSAsset::Snapshot s(DS_DB);
    auto ident = s.identity();
    EXPECT_EQ(ident["schema"], DSAsset::SCHEMA_VERSION);
    EXPECT_EQ(ident["instance"].size(), 32u);
    EXPECT_NE(ident["decoderSemantics"], DSAsset::DECODER_SEMANTICS); //refused by the API until rebuilt
    EXPECT_EQ(ident["boundAtHeight"], "1");                            //nothing indexed was touched
}

TEST_F(DSAssetDatabase, unknownFutureSchemaIsRefused) {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(DS_DB.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "INSERT INTO dsidentity VALUES ('profile','regtest');"
                                "INSERT INTO dsidentity VALUES ('genesis','4598a0f2b823aaf9e77ee6d5e46f1edb824191dcd48b08437b7cec17e6ae6e26');"
                                "INSERT INTO dsidentity VALUES ('schema','dsip0001-9');",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);
    EXPECT_NE(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS, DSAsset::DECODER_SEMANTICS, "c1"), "");
}

/*
 * ---------- Phase 02.1: REV-05 / REV-06 snapshot integrity ----------
 */
TEST_F(DSAssetDatabase, negativeQuantitiesAreCorruptionNotHugeNumbers) {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(DS_DB.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "INSERT INTO utxos (address, txid, vout, aout, assetIndex, amount, heightCreated) "
                                "VALUES ('a', x'11', 0, 0, 2, -1, 5);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "INSERT INTO utxos (address, txid, vout, aout, assetIndex, amount, heightCreated) "
                                "VALUES ('a', x'22', 0, NULL, 1, 5, -3);",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(raw);
    DSAsset::Snapshot s(DS_DB);
    EXPECT_THROW(s.outpointRows("11", 0), DSAsset::SnapshotError);
    EXPECT_THROW(s.rowsCreatedBy("22"), DSAsset::SnapshotError);
}

TEST_F(DSAssetDatabase, pruneHeightIsVisibleToTheSnapshot) {
    {
        DSAsset::Snapshot s(DS_DB);
        uint64_t h = 123;
        EXPECT_FALSE(s.prunedBelow(h));
    }
    db->pruneUTXO(4);
    DSAsset::Snapshot s(DS_DB);
    uint64_t h = 0;
    EXPECT_TRUE(s.prunedBelow(h));
    EXPECT_EQ(h, 4u);
    std::string hash;
    EXPECT_FALSE(s.blockHash(3, hash)); //block rows below the prune height are gone too
    EXPECT_TRUE(s.blockHash(4, hash));
}

/*
 * ---------- Phase 02.1: REV-10 capability truthfulness ----------
 */
TEST(DSAssetCapabilities, experimentalAssetScriptsRegtestOnlyOneTypeAtATime) {
    DSAsset::NetworkProfile saved = DSAsset::activeProfile();
    std::string why;
    DSAsset::setActiveProfile(DSAsset::resolveProfile("main", DSAsset::MAINNET_GENESIS));
    EXPECT_FALSE(DSAsset::setExperimentalAssetScripts("witness_v0_scripthash", why));
    EXPECT_NE(why.find("regtest"), std::string::npos) << why;
    DSAsset::setActiveProfile(DSAsset::resolveProfile("regtest", DSAsset::REGTEST_GENESIS));
    for (const char* bad: {"pubkeyhash", "witness_v0_keyhash", "nonstandard", "multisig", "witness_v0_scripthash:sign"}) {
        why.clear();
        EXPECT_FALSE(DSAsset::setExperimentalAssetScripts(bad, why)) << bad;
        EXPECT_FALSE(why.empty()) << bad;
    }
    for (const auto& kv: DSAsset::scriptCapabilities()) EXPECT_FALSE(kv.second.experimental) << kv.first;
    ASSERT_TRUE(DSAsset::setExperimentalAssetScripts("witness_v0_scripthash:receive", why)) << why;
    auto m = DSAsset::scriptCapabilities();
    EXPECT_TRUE(m.at("witness_v0_scripthash").assetOutputs);
    EXPECT_FALSE(m.at("witness_v0_scripthash").assetInputs);
    EXPECT_TRUE(m.at("witness_v0_scripthash").experimental);
    EXPECT_FALSE(m.at("scripthash").assetOutputs || m.at("witness_v1_taproot").assetOutputs);
    EXPECT_FALSE(m.at("witness_v0_scripthash").contractFunding || m.at("witness_v0_scripthash").recovery);
    //re-configuring an experimental type is allowed; it is not "proven"
    ASSERT_TRUE(DSAsset::setExperimentalAssetScripts("witness_v0_scripthash,witness_v1_taproot:spend", why)) << why;
    m = DSAsset::scriptCapabilities();
    EXPECT_TRUE(m.at("witness_v0_scripthash").assetInputs && m.at("witness_v0_scripthash").assetOutputs);
    EXPECT_TRUE(m.at("witness_v1_taproot").assetInputs);
    EXPECT_FALSE(m.at("witness_v1_taproot").assetOutputs);
    //an empty setting restores the proven matrix
    ASSERT_TRUE(DSAsset::setExperimentalAssetScripts("", why));
    for (const auto& kv: DSAsset::scriptCapabilities()) EXPECT_FALSE(kv.second.experimental) << kv.first;
    EXPECT_FALSE(DSAsset::scriptCapabilities().at("witness_v0_scripthash").assetOutputs);
    DSAsset::setActiveProfile(saved);
}

TEST(DSAssetCapabilities, onlyProvenScriptTypesCarryAssets) {
    const auto& m = DSAsset::scriptCapabilities();
    for (const char* t: {"pubkeyhash", "witness_v0_keyhash"}) {
        ASSERT_TRUE(m.count(t)) << t;
        EXPECT_TRUE(m.at(t).assetInputs && m.at(t).assetOutputs) << t;
    }
    for (const char* t: {"scripthash", "witness_v0_scripthash", "witness_v1_taproot"}) {
        ASSERT_TRUE(m.count(t)) << t;
        EXPECT_TRUE(m.at(t).recognized) << t;
        EXPECT_FALSE(m.at(t).assetInputs || m.at(t).assetOutputs) << t;
    }
    for (const auto& kv: m) {
        EXPECT_FALSE(kv.second.contractFunding) << kv.first;
        EXPECT_FALSE(kv.second.recovery) << kv.first;
    }
    EXPECT_EQ(m.count("pubkey"), 0u);
    EXPECT_EQ(m.count("multisig"), 0u);
    EXPECT_EQ(m.count("nonstandard"), 0u);
}

//Phase 03.1: the verification profile is explicit; unknown names are refused, never defaulted
TEST(DSAssetCapabilities, verificationProfileExplicitUnknownRefused) {
    std::string why;
    EXPECT_TRUE(DSAsset::setVerificationProfile("standard", why));
    EXPECT_FALSE(DSAsset::fullHistoryProfile());
    EXPECT_TRUE(DSAsset::setVerificationProfile("fullhistory", why));
    EXPECT_TRUE(DSAsset::fullHistoryProfile());
    EXPECT_FALSE(DSAsset::setVerificationProfile("archival", why));
    EXPECT_NE(why.find("unknown verification profile"), std::string::npos);
    EXPECT_TRUE(DSAsset::fullHistoryProfile()); //a refused name changes nothing
    EXPECT_TRUE(DSAsset::setVerificationProfile("", why)); //empty = standard (the default)
    EXPECT_FALSE(DSAsset::fullHistoryProfile());
}
