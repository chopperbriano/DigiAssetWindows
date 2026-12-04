#include "gtest/gtest.h"
#include "Database.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

// Functional tests: UTXO lifecycle, block chains, asset operations

class DatabaseFuncTest : public ::testing::Test {
protected:
    std::string dbFile;
    Database* db = nullptr;

    void SetUp() override {
        static int counter = 0;
        dbFile = "_testFunc_" + std::to_string(counter++) + ".db";
        std::remove(dbFile.c_str());
        db = new Database(dbFile);
    }

    void TearDown() override {
        delete db;
        db = nullptr;
        std::remove(dbFile.c_str());
    }

    // Helper: insert a chain of blocks
    void insertBlockChain(unsigned int from, unsigned int to) {
        std::string hash = "aabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccdd";
        for (unsigned int h = from; h <= to; h++) {
            db->insertBlock(h, hash, 1389393000 + h, h % 5, 0.001 * h);
        }
    }
};

// --- Block Chain Tests ---

TEST_F(DatabaseFuncTest, BlockChainSequence) {
    insertBlockChain(2, 100);
    EXPECT_EQ(db->getBlockHeight(), 100u);
}

TEST_F(DatabaseFuncTest, BlockChainRewind) {
    insertBlockChain(2, 50);
    EXPECT_EQ(db->getBlockHeight(), 50u);

    db->clearBlocksAboveHeight(25);
    EXPECT_EQ(db->getBlockHeight(), 25u);
}

TEST_F(DatabaseFuncTest, BlockChainRewindAndRebuild) {
    insertBlockChain(2, 50);
    db->clearBlocksAboveHeight(25);
    insertBlockChain(26, 75);
    EXPECT_EQ(db->getBlockHeight(), 75u);
}

TEST_F(DatabaseFuncTest, BlockInsertOrReplaceIdempotent) {
    std::string hash = "aabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccdd";
    db->insertBlock(2, hash, 100, 1, 0.5);
    db->insertBlock(2, hash, 100, 1, 0.5); // duplicate
    db->insertBlock(2, hash, 200, 2, 1.0); // update
    EXPECT_EQ(db->getBlockHeight(), 2u);
}

// --- Transaction Batching Tests ---

TEST_F(DatabaseFuncTest, TransactionBatchInsert) {
    db->startTransaction();
    insertBlockChain(2, 101);
    db->endTransaction();
    EXPECT_EQ(db->getBlockHeight(), 101u);
}

TEST_F(DatabaseFuncTest, NestedTransactionDepth3) {
    db->startTransaction();
    db->startTransaction();
    db->startTransaction();
    insertBlockChain(2, 10);
    db->endTransaction();
    db->endTransaction();
    db->endTransaction();
    EXPECT_EQ(db->getBlockHeight(), 10u);
}

TEST_F(DatabaseFuncTest, TransactionRollbackSafety) {
    // Simulate: start transaction, insert, end transaction
    // Then verify data persists
    db->startTransaction();
    std::string hash = "aabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccdd";
    db->insertBlock(2, hash, 100, 1, 0.5);
    db->endTransaction();

    // Reopen DB and verify
    delete db;
    db = new Database(dbFile);
    EXPECT_EQ(db->getBlockHeight(), 2u);
}

// --- Flag Persistence Tests ---

TEST_F(DatabaseFuncTest, FlagPersistsAcrossReopen) {
    db->setBeenPrunedNonAssetUTXOHistory(true);
    delete db;
    db = new Database(dbFile);
    EXPECT_TRUE(db->getBeenPrunedNonAssetUTXOHistory());
}

// --- Write Verification Modes ---

TEST_F(DatabaseFuncTest, SyncModeAfterDisableVerification) {
    db->disableWriteVerification();
    // Should still function correctly
    insertBlockChain(2, 50);
    EXPECT_EQ(db->getBlockHeight(), 50u);

    // Reopen and verify persistence (MEMORY journal may lose data on crash
    // but clean close should persist)
    delete db;
    db = new Database(dbFile);
    EXPECT_EQ(db->getBlockHeight(), 50u);
}

// --- Asset Count Tests ---

TEST_F(DatabaseFuncTest, AssetCountStartsAtOne) {
    // DigiByte native asset is index 1
    EXPECT_EQ(db->getAssetCountOnChain(), 1u);
}

// --- ClearBlocksAboveHeight Edge Cases ---

TEST_F(DatabaseFuncTest, ClearAtHeight1DoesNotDeleteGenesis) {
    db->clearBlocksAboveHeight(1);
    EXPECT_EQ(db->getBlockHeight(), 1u);
}

TEST_F(DatabaseFuncTest, ClearAboveHigherThanMax) {
    insertBlockChain(2, 10);
    db->clearBlocksAboveHeight(999);
    EXPECT_EQ(db->getBlockHeight(), 10u); // nothing deleted
}

// --- Regression: SQLite return code checks ---

TEST_F(DatabaseFuncTest, RegressionInsertReturnCode) {
    // This tests that INSERT statements check SQLITE_DONE not SQLITE_OK
    // The addWatchAddress bug was checking != SQLITE_OK which always threw
    std::string hash = "aabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccddaabbccdd";
    EXPECT_NO_THROW(db->insertBlock(2, hash, 100, 1, 0.5));
}

// --- Permanent Storage Pool keys ---

TEST_F(DatabaseFuncTest, PoolMembershipIsUnique) {
    db->addAssetToPool(1, 42);
    db->addAssetToPool(1, 42); //INSERT OR IGNORE now has a key to ignore on
    db->addAssetToPool(2, 42);
    EXPECT_EQ(db->listPoolsAssetIsIn(42).size(), 2u);

    db->addToPermanent(1, "QmTestCid");
    db->addToPermanent(1, "QmTestCid");
    EXPECT_EQ(db->getPSPFileList(1).size(), 1u);
}

// --- Write gate between the analyzer's transaction and other threads ---

TEST_F(DatabaseFuncTest, OtherThreadWriteWaitsForTransactionAndSurvivesRollback) {
    db->startTransaction();
    std::atomic<bool> done{false};
    std::thread writer([this, &done]() {
        db->addToPermanent(1, "QmOutsideWrite");
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(done) << "a write from another thread must not join the open transaction";

    db->abortTransaction(); //the analyzer's block failed and was rolled back
    writer.join();
    EXPECT_TRUE(done);
    EXPECT_EQ(db->getPSPFileList(1).size(), 1u) << "the other thread's write must not be rolled back with it";
}

TEST_F(DatabaseFuncTest, TransactionOwnerWritesPassThroughGate) {
    db->startTransaction();
    db->addToPermanent(1, "QmOwnWrite"); //same thread as the transaction: must not deadlock
    db->endTransaction();
    EXPECT_EQ(db->getPSPFileList(1).size(), 1u);
}
