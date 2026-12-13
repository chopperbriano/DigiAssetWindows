//
// Tests for src/PermanentStoragePool/PermanentStoragePoolList.cpp
// Needs bin/config.cfg to exist(same requirement as the other PSP tests).
//

#include "AppMain.h"
#include "Database.h"
#include "PermanentStoragePool/PermanentStoragePoolList.h"
#include "gtest/gtest.h"
#include <cstdio>
#include <fstream>

TEST(PermanentStoragePoolList, poolAccess) {
    //pool initialization checks the database for content that needs repinning
    const std::string dbPath = "../tests/testFiles/pspListTest.db";
    remove(dbPath.c_str());
    remove((dbPath + "-wal").c_str());
    remove((dbPath + "-shm").c_str());
    Database db(dbPath);
    AppMain* appMain = AppMain::GetInstance();
    appMain->setDatabase(&db);

    //isolated config (DigiScript Phase 02.1, section 6): this test checks the pool list, not
    //subscription.  It used to read the working config.cfg, where every pool defaults to
    //subscribed: that asks DigiByte Core's wallet for a payout address (getnewaddress, a wallet
    //write) and starts the pools' clients against their external servers.  Without a Core it
    //failed with "Not available"; with a developer's real config it mutated their wallet.
    const std::string cfgPath = "pspListTest.cfg";
    {
        std::ofstream cfg(cfgPath);
        cfg << "psp0subscribe=0\npsp1subscribe=0\npsp2subscribe=0\npsp3subscribe=0\n";
    }
    {
        PermanentStoragePoolList list(cfgPath);

        //four known pools: local(0), mctrivia(1, legacy), digistamp(2), custompool(3)
        ASSERT_EQ(list.getPoolCount(), (unsigned int) 4);
        EXPECT_EQ(list.getPool(0)->getName(), "Local Storage");
        EXPECT_FALSE(list.getPool(1)->getName().empty());
        EXPECT_FALSE(list.getPool(2)->getName().empty());
        EXPECT_FALSE(list.getPool(3)->getName().empty());

        //out of range throws
        EXPECT_THROW(list.getPool(4), std::out_of_range);

        //iteration sees every pool
        unsigned int count = 0;
        for (const auto& pool: list) {
            EXPECT_NE(pool.get(), nullptr);
            count++;
        }
        EXPECT_EQ(count, list.getPoolCount());

        //getRandomPool never returns the local pool(index 0)
        for (int i = 0; i < 50; i++) {
            EXPECT_NE(list.getRandomPool(), list.getPool(0));
        }
    }

    appMain->reset();
    remove(cfgPath.c_str());
    remove(dbPath.c_str());
    remove((dbPath + "-wal").c_str());
    remove((dbPath + "-shm").c_str());
}
