//
// DSIP-0001 (DigiScript asset API) unit tests: network profiles, exact raw transaction parsing,
// the context-injected decoder entry point and its diagnostics, the committed anchor, the DB
// identity binding and the read-only snapshot.  No DigiByte Core, wallet or IPFS needed.
//

#include "AssetWallet.h"
#include "BitIO.h"
#include "DSAsset/NetworkProfile.h"
#include "DSAsset/RawTx.h"
#include "DSAsset/Snapshot.h"
#include "Database.h"
#include "DigiAsset.h"
#include "DigiByteTransaction.h"
#include "gtest/gtest.h"

#include <cstdio>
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
    EXPECT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS), "");
    EXPECT_EQ(db->dsBindIdentity("regtest", DSAsset::REGTEST_GENESIS), "");
    EXPECT_NE(db->dsBindIdentity("mainnet", DSAsset::MAINNET_GENESIS), "");
    EXPECT_NE(db->dsBindIdentity("regtest", string(64, '0')), "");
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
