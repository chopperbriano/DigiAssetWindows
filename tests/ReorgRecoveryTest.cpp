//
// The chain this node indexed is not the chain DigiByte Core is on any more, and the change happened
// while the node was not looking: it was stopped, or it was recovering from an error.
//
// The node notices a reorganisation by comparing its own record of a block with DigiByte Core's.  The
// start up and the error recovery used to take both from DigiByte Core, so they always matched and
// whatever the replaced blocks had left below the newest one stayed in the database.
//

#include "AppMain.h"
#include "ChainAnalyzer.h"
#include "Database.h"
#include "FakeDigiByteCore.h"
#include "RPC/Cache.h"
#include "gtest/gtest.h"
#include <cstdio>
#include <memory>
#include <string>

using namespace std;

//Reaches into ChainAnalyzer(friend) to run the start up and single passes without the sync thread.
class ReorgHarness {
    ChainAnalyzer _analyzer;

public:
    ReorgHarness() { _analyzer.setTrackDigiDollar(false); }
    void start() {
        _analyzer.startupFunction();
        _analyzer.watchdogStop();
    }
    void rewind() { _analyzer.phaseRewind(); }
    ///One pass, which has to end in an error or it would carry on to the tip
    void pass() {
        _analyzer.mainFunction();
        _analyzer.watchdogStop();
    }
    bool failed() const { return _analyzer._lastPassFailed; }
    unsigned int height() const { return _analyzer.getSyncHeight(); }
};

class ReorgRecovery : public ::testing::Test {
protected:
    const string DB_PATH = "../tests/testFiles/_reorg_test.db";
    const string CORE_CONFIG = "_reorgCore.cfg";
    unique_ptr<FakeDigiByteCore> fake;
    unique_ptr<DigiByteCore> core;
    unique_ptr<RPC::Cache> cache;
    unique_ptr<Database> db;

    void removeDatabase() {
        for (const char* end: {"", "-wal", "-shm"}) remove((DB_PATH + end).c_str());
    }

    void SetUp() override {
        removeDatabase();
        fake.reset(new FakeDigiByteCore(CORE_CONFIG));
        core = fake->connect();
        cache.reset(new RPC::Cache());
        db.reset(new Database(DB_PATH));
        AppMain* main = AppMain::GetInstance();
        main->reset();
        main->setDatabase(db.get());
        main->setDigiByteCore(core.get());
        main->setRpcCache(cache.get());
    }

    void TearDown() override {
        AppMain::GetInstance()->reset();
        db.reset();
        cache.reset();
        core.reset();
        fake.reset();
        removeDatabase();
    }

    ///blocks this node indexed.  replaced: DigiByte Core has a different block at that height now
    void storeBlocks(unsigned int from, unsigned int to, bool replaced = false) {
        for (unsigned int height = from; height <= to; height++) {
            string hash = FakeDigiByteCore::blockHash(height);
            if (replaced) hash[0] = 'f';
            db->insertBlock(height, hash, 1797963309, 1, 1.0);
        }
    }

    void storeCoin(const string& address, unsigned int height) {
        AssetUTXO coin;
        string digits = to_string(height);
        coin.txid = string(64 - digits.size(), 'a') + digits;
        coin.vout = 0;
        coin.address = address;
        coin.digibyte = 100000;
        db->createUTXO(coin, height, false);
    }

    size_t coins(const string& address) { return db->getAddressUTXOs(address).size(); }
};

TEST_F(ReorgRecovery, reorgWhileStoppedIsRewound) {
    storeBlocks(100, 105);
    storeBlocks(106, 110, true);
    storeCoin("dgb1qkept", 104);
    storeCoin("dgb1qreplaced", 108);

    ReorgHarness analyzer;
    analyzer.start();
    EXPECT_EQ(analyzer.height(), 110u);
    analyzer.rewind();

    EXPECT_EQ(analyzer.height(), 105u);
    EXPECT_EQ(db->getBlockHeight(), 105u);
    EXPECT_EQ(db->getBlockHash(105), FakeDigiByteCore::blockHash(105));
    EXPECT_EQ(coins("dgb1qkept"), 1u);
    EXPECT_EQ(coins("dgb1qreplaced"), 0u) << "a coin from a replaced block was left behind";
}

TEST_F(ReorgRecovery, reorgDuringAnErrorIsRewound) {
    storeBlocks(100, 110);
    storeCoin("dgb1qkept", 104);
    ReorgHarness analyzer;
    analyzer.start();

    //DigiByte Core stops answering, and has moved to another chain by the time it is back
    fake->failBlockHash(110, true);
    analyzer.pass();
    ASSERT_TRUE(analyzer.failed());
    db->clearBlocksAboveHeight(105);
    storeBlocks(106, 110, true);
    storeCoin("dgb1qreplaced", 108);

    fake->failBlockHash(110, false);
    fake->failBlockHash(400, true); //so the pass ends.  While catching up only every 100th hash is asked for
    analyzer.pass();
    ASSERT_TRUE(analyzer.failed());

    EXPECT_GT(db->getBlockHeight(), 110u) << "the sync has to carry on after the rewind";
    for (unsigned int height = 100; height <= db->getBlockHeight(); height++) {
        ASSERT_EQ(db->getBlockHash(height), FakeDigiByteCore::blockHash(height)) << "block " << height;
    }
    EXPECT_EQ(coins("dgb1qkept"), 1u);
    EXPECT_EQ(coins("dgb1qreplaced"), 0u) << "a coin from a replaced block was left behind";
}

TEST_F(ReorgRecovery, sameChainIsLeftAlone) {
    storeBlocks(100, 110);
    storeCoin("dgb1qkept", 108);
    ReorgHarness analyzer;
    analyzer.start();
    analyzer.rewind();
    EXPECT_EQ(analyzer.height(), 110u);
    EXPECT_EQ(db->getBlockHeight(), 110u);
    EXPECT_EQ(coins("dgb1qkept"), 1u);
}

//a new node holds only the first block, which has to match DigiByte Core's
TEST_F(ReorgRecovery, newDatabaseStartsAtTheFirstBlock) {
    ReorgHarness analyzer;
    ASSERT_NO_THROW(analyzer.start());
    EXPECT_EQ(analyzer.height(), 1u);
    EXPECT_EQ(db->getBlockHash(1), "4da631f2ac1bed857bd968c67c913978274d8aabed64ab2bcebc1665d7f4d3a0");
}

//Blocks are saved 100 at a time while catching up.  An error part way through undoes the open batch,
//and the next pass has to redo all of it
TEST_F(ReorgRecovery, noBlockIsSkippedAfterAnError) {
    storeBlocks(200, 200);
    ReorgHarness analyzer;
    analyzer.start();

    fake->failBlockHash(400, true);
    analyzer.pass();
    ASSERT_TRUE(analyzer.failed());
    const unsigned int saved = db->getBlockHeight();
    EXPECT_LT(saved, 400u);

    fake->failBlockHash(400, false);
    fake->failBlockHash(700, true);
    analyzer.pass();

    //what a restart would find
    db.reset();
    db.reset(new Database(DB_PATH));
    AppMain::GetInstance()->setDatabase(db.get());
    EXPECT_GT(db->getBlockHeight(), 400u);
    for (unsigned int height = 200; height <= db->getBlockHeight(); height++) {
        ASSERT_NO_THROW(db->getBlockHash(height)) << "block " << height << " was skipped";
    }
}
