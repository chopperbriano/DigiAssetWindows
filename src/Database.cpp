//
// Created by mctrivia on 30/01/23.
//

// Database.cpp
// Implementation of the Database class (see Database.h). Opens/creates the
// SQLite file, migrates its schema up to the current version (buildTables),
// pre-compiles every query into a reusable Statement (initializeClassValues),
// and implements all the per-table read/write operations the node's chain
// analyzer and RPC/web layer rely on, plus the periodic algo/address stats
// generation and the Permanent Storage Pool bookkeeping. Sections are separated
// by large ASCII-art banners (Build Tables, Initialize, Constructor,
// Performance, Reset, Asset/Flag/Block/UTXO/Exchange/KYC/Vote/IPFS/Domain/
// Permanent/Stats tables, Helpers). Errors are surfaced as Database::exception
// subclasses; handleSpecialErrors() logs the underlying sqlite message.

#include "Database.h"
#include "AppMain.h"
#include "Blob.h"
#include "DigiAsset.h"
#include "DigiAssetConstants.h"
#include "DigiByteDomain.h"
#include "Log.h"
#include "PermanentStoragePool/PermanentStoragePoolList.h"
#include "utils.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sqlite3.h>
#include <stdio.h>


using namespace std;

namespace {
    /**
     * Make sure chain analyzer gets a chance to sync fully
     * @param analyzer
     */
    void waitForSync(ChainAnalyzer* analyzer) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        while (analyzer->getSync() != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }
} // namespace

/**
 * Defines default IPFS callbacks
 */
// Construct-on-first-use: the map (seeded with the "" do-nothing callback) and
// its lock are function-local statics, so they're built the first time ANY code
// touches them - including a static_block registration during program init -
// regardless of translation-unit link order. (fixes the static-init-order crash)
std::map<std::string, IPFSCallbackFunction>& Database::ipfsCallbacks() {
    static std::map<std::string, IPFSCallbackFunction> callbacks = {
            {"",
             [](const std::string&, const std::string&, const std::string&, bool) {}} //generic do nothing callback
    };
    return callbacks;
}
// One lock for every access to ipfsCallbacks() (see header note). (audit M5)
std::mutex& Database::ipfsCallbacksMutex() {
    static std::mutex m;
    return m;
}

/*
██████╗ ██╗   ██╗██╗██╗     ██████╗     ████████╗ █████╗ ██████╗ ██╗     ███████╗███████╗
██╔══██╗██║   ██║██║██║     ██╔══██╗    ╚══██╔══╝██╔══██╗██╔══██╗██║     ██╔════╝██╔════╝
██████╔╝██║   ██║██║██║     ██║  ██║       ██║   ███████║██████╔╝██║     █████╗  ███████╗
██╔══██╗██║   ██║██║██║     ██║  ██║       ██║   ██╔══██║██╔══██╗██║     ██╔══╝  ╚════██║
██████╔╝╚██████╔╝██║███████╗██████╔╝       ██║   ██║  ██║██████╔╝███████╗███████╗███████║
╚═════╝  ╚═════╝ ╚═╝╚══════╝╚═════╝        ╚═╝   ╚═╝  ╚═╝╚═════╝ ╚══════╝╚══════╝╚══════╝
 */

/**
 * Creates the tables needed by the database
 * Possible Errors:
 *  exceptionFailedInsert,
 *  exceptionFailedToCreateTable
 */
void Database::buildTables(unsigned int dbVersionNumber) {
    unsigned int skipUpToVersion = 0;
    vector<function<void()>> lambdaFunctions = {

            //Define Version 4 table setup
            [&]() {
                char* zErrMsg = nullptr;
                int rc;
                // Idempotent: CREATE TABLE IF NOT EXISTS + INSERT OR IGNORE so this
                // step can safely RE-RUN on a half-built DB (e.g. after a torn write)
                // without ever throwing "table already exists". dbVersion is upserted
                // so a partial DB is completed and correctly marked version 6.
                const char* sql =
                        //chain data tables
                        "BEGIN TRANSACTION;"

                        "CREATE TABLE IF NOT EXISTS \"assets\" (\"assetIndex\" INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, \"assetId\" TEXT NOT NULL, \"cid\" TEXT, \"issueAddress\" TEXT NOT NULL, \"rules\" BLOB, \"heightCreated\" INTEGER NOT NULL, \"heightUpdated\" INTEGER NOT NULL, \"expires\" INTEGER);"
                        "INSERT OR IGNORE INTO \"assets\" VALUES (1,'DigiByte','QmfSVLAntanDUKrEHUnTXRh53GLUBHFfxk5x6LH4zz9PM4','STANDARD','',1,1,NULL);"

                        "CREATE TABLE IF NOT EXISTS \"blocks\" (\"height\" INTEGER NOT NULL, \"hash\" BLOB NOT NULL, \"time\" INTEGER NOT NULL, \"algo\" INTEGER NOT NULL, \"difficulty\" REAL NOT NULL, PRIMARY KEY(\"height\"));"
                        "INSERT OR IGNORE INTO \"blocks\" VALUES (1,X'4da631f2ac1bed857bd968c67c913978274d8aabed64ab2bcebc1665d7f4d3a0',1389392876,1,0.000244140625);"

                        "CREATE TABLE IF NOT EXISTS \"exchange\" (\"address\" TEXT NOT NULL, \"index\" INTEGER NOT NULL, \"height\" INTEGER NOT NULL, \"value\" REAL NOT NULL, PRIMARY KEY(\"address\",\"index\",\"height\"));"

                        "CREATE TABLE IF NOT EXISTS \"exchangeWatch\" (\"address\" TEXT NOT NULL, PRIMARY KEY(\"address\"));"
                        "INSERT OR IGNORE INTO \"exchangeWatch\" VALUES (\"dgb1qunxh378eltj2jrwza5sj9grvu5xud43vqvudwh\");"
                        "INSERT OR IGNORE INTO \"exchangeWatch\" VALUES (\"dgb1qlk3hldeynl3prqw259u8gv0jh7w5nwppxlvt3v\");"

                        //Our idempotent form (IF NOT EXISTS / OR IGNORE / upsert) is kept - it
                        //lets a partially-created database be re-opened instead of erroring -
                        //while adopting upstream's v7 schema: the new ddSyncHeight flag and the
                        //bumped dbVersion.
                        "CREATE TABLE IF NOT EXISTS \"flags\" (\"key\" TEXT NOT NULL, \"value\" INTEGER NOT NULL, PRIMARY KEY(\"key\"));"
                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"wasPrunedExchangeHistory\",-1);"
                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"wasPrunedUTXOHistory\",-1);"
                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"wasPrunedVoteHistory\",-1);"
                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"wasPrunedNonAssetUTXOHistory\",0);"
                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"ddSyncHeight\",0);"
                        "INSERT INTO \"flags\"(\"key\",\"value\") VALUES (\"dbVersion\",7) ON CONFLICT(\"key\") DO UPDATE SET \"value\"=7;"

                        "CREATE TABLE IF NOT EXISTS \"kyc\" (\"address\" TEXT NOT NULL, \"country\" TEXT NOT NULL, \"name\" TEXT NOT NULL, \"hash\" BLOB NOT NULL, \"height\" INTEGER NOT NULL, \"revoked\" INTEGER, PRIMARY KEY(\"address\"));"

                        "CREATE TABLE IF NOT EXISTS \"utxos\" (\"address\" TEXT NOT NULL, \"txid\" BLOB NOT NULL, \"vout\" INTEGER NOT NULL, \"aout\" INTEGER, \"assetIndex\" Integer NOT NULL, \"amount\" INTEGER NOT NULL, \"heightCreated\" INTEGER NOT NULL, \"heightDestroyed\" INTEGER, issuance INTEGER, spentTXID BLOB DEFAULT null, PRIMARY KEY(\"address\",\"txid\",\"vout\",\"aout\"));"
                        "CREATE INDEX IF NOT EXISTS idx_utxos_txid_vout ON utxos(txid, vout);"
                        "CREATE INDEX IF NOT EXISTS idx_utxos_txid_vout_aout ON utxos(txid, vout, aout);"

                        "CREATE TABLE IF NOT EXISTS \"votes\" (\"assetIndex\" Integer NOT NULL, \"address\" TEXT NOT NULL, \"height\" INTEGER NOT NULL, \"count\" INTEGER NOT NULL, PRIMARY KEY(\"assetIndex\",\"address\",\"height\"));"

                        //IPFS job tables
                        "CREATE TABLE IF NOT EXISTS \"ipfs\" (\"jobIndex\" INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, \"sync\" TEXT NOT NULL, \"lock\" BOOL NOT NULL, \"cid\" TEXT NOT NULL, \"extra\" TEXT, \"callback\" TEXT NOT NULL, \"pause\" INTEGER, \"maxTime\" INTEGER);"
                        "INSERT OR IGNORE INTO \"ipfs\" VALUES (1,'pin',false,'QmfSVLAntanDUKrEHUnTXRh53GLUBHFfxk5x6LH4zz9PM4','','',NULL,NULL);" //DigiByte Native Coin data
                        "INSERT OR IGNORE INTO \"ipfs\" VALUES (2,'pin',false,'QmSAcz2H7veyeuuSyACLkSj9ts9EWm1c9v7uTqbHynsVbj','','',NULL,NULL);" //DigiByte Logo

                        //PSP tables
                        "CREATE TABLE IF NOT EXISTS \"pspFiles\" (\"cid\" TEXT NOT NULL,\"poolIndex\");"
                        "CREATE TABLE IF NOT EXISTS \"pspAssets\" (\"assetIndex\" INT NOT NUll,\"poolIndex\");"

                        //DigiByte Domain tables
                        "CREATE TABLE IF NOT EXISTS \"domains\" (\"domain\" TEXT NOT NULL, \"assetId\" TEXT NOT NULL, \"revoked\" BOOL NOT NULL);"
                        "CREATE TABLE IF NOT EXISTS \"domainsMasters\" (\"assetId\" TEXT NOT NULL, \"active\" BOOL NOT NULL);"
                        "INSERT OR IGNORE INTO \"domainsMasters\" VALUES (\"Ua7Bd7UVtrzavSHhpHxHZ2nzS2hGaHXRMT9sqy\",true);"

                        //Unknown Data table
                        "CREATE TABLE IF NOT EXISTS \"unknown\" (\"txid\" BLOB NOT NULL, \"data\" BLOB NOT NULL);"

                        //Encrypted keys table
                        "CREATE TABLE IF NOT EXISTS \"encryptedkeys\" (\"address\" TEXT NOT NULL, \"data\" BLOB NOT NULL, PRIMARY KEY(\"address\"));"

                        //DigiDollar tables(see the 6 to 7 migration below for column meanings)
                        //IF NOT EXISTS matches the rest of this fresh-create block: it lets a
                        //partially-created database be re-opened instead of erroring out.
                        "CREATE TABLE IF NOT EXISTS \"ddutxos\" (\"txid\" BLOB NOT NULL, \"vout\" INTEGER NOT NULL, \"address\" TEXT NOT NULL, \"amount\" INTEGER NOT NULL, \"heightCreated\" INTEGER NOT NULL, \"heightDestroyed\" INTEGER, \"spentTXID\" BLOB DEFAULT NULL, PRIMARY KEY(\"txid\",\"vout\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_address ON ddutxos(address, heightDestroyed);"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_heightCreated ON ddutxos(heightCreated);"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_heightDestroyed ON ddutxos(heightDestroyed);"
                        "CREATE TABLE IF NOT EXISTS \"ddvaults\" (\"txid\" BLOB NOT NULL, \"vout\" INTEGER NOT NULL, \"address\" TEXT NOT NULL, \"collateral\" INTEGER NOT NULL, \"minted\" INTEGER NOT NULL, \"lockHeight\" INTEGER NOT NULL, \"lockTier\" INTEGER NOT NULL, \"heightCreated\" INTEGER NOT NULL, \"heightRedeemed\" INTEGER, \"redeemedTXID\" BLOB DEFAULT NULL, PRIMARY KEY(\"txid\",\"vout\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_address ON ddvaults(address, heightRedeemed);"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_heightCreated ON ddvaults(heightCreated);"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_heightRedeemed ON ddvaults(heightRedeemed);"
                        "CREATE TABLE IF NOT EXISTS \"ddoracle\" (\"epoch\" INTEGER NOT NULL, \"height\" INTEGER NOT NULL, \"price\" INTEGER NOT NULL, \"time\" INTEGER NOT NULL, \"participants\" INTEGER NOT NULL, PRIMARY KEY(\"epoch\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddoracle_height ON ddoracle(height);"

                        "COMMIT;";
                rc = sqlite3_exec(_db, sql, Database::defaultCallback, nullptr, &zErrMsg);
                skipUpToVersion = 7; //fresh database is already current, skip every migration step
                if (rc != SQLITE_OK) {
                    // Surface the ACTUAL sqlite error - "database is locked",
                    // "disk I/O error", "database disk image is malformed"
                    // (corrupt), "table ... already exists" (half-created), etc.
                    // so the FATAL line says WHY instead of a useless generic.
                    std::string err = zErrMsg ? zErrMsg : sqlite3_errmsg(_db);
                    sqlite3_free(zErrMsg);
                    throw exceptionFailedToCreateTable("Table creation failed (rc=" + std::to_string(rc) + "): " + err);
                }
            },


            //Define what is changed from version 1 to version 2
            [&]() {
                Log* log = Log::GetInstance();
                log->addMessage("Unsupported database version.", Log::CRITICAL);
                throw runtime_error("Unsupported database version.");
            },


            //Define what is changed from version 2 to version 3
            [&]() {
                Log* log = Log::GetInstance();
                log->addMessage("Unsupported database version.", Log::CRITICAL);
                throw runtime_error("Unsupported database version.");
            },


            //Define what is changed from version 3 to version 4
            [&]() {
                Log* log = Log::GetInstance();
                log->addMessage("Unsupported database version.", Log::CRITICAL);
                throw runtime_error("Unsupported database version.");
            },


            //Define what is changed from version 4 to version 5
            [&]() {
                Log* log = Log::GetInstance();
                log->addMessage("Unsupported database version.", Log::CRITICAL);
                throw runtime_error("Unsupported database version.");
            },


            //Define what is changed from version 5 to version 6
            [&]() {
                char* zErrMsg = nullptr;
                int rc;

                const char* sql = "BEGIN TRANSACTION;"
                                  "CREATE TABLE IF NOT EXISTS \"unknown\" (\"txid\" BLOB NOT NULL, \"data\" BLOB NOT NULL);"
                                  "CREATE TABLE IF NOT EXISTS \"encryptedkeys\" (\"address\" TEXT NOT NULL, \"data\" BLOB NOT NULL, PRIMARY KEY(\"address\"));"
                                  "UPDATE \"flags\" set \"value\"=6 WHERE \"key\"=\"dbVersion\";"
                                  "COMMIT;";
                rc = sqlite3_exec(_db, sql, Database::defaultCallback, nullptr, &zErrMsg);
                if (rc != SQLITE_OK) {
                    std::string err = zErrMsg ? zErrMsg : sqlite3_errmsg(_db);
                    sqlite3_free(zErrMsg);
                    throw exceptionFailedToCreateTable("Table upgrade (5->6) failed (rc=" + std::to_string(rc) + "): " + err);
                }
            },


            //Define what is changed from version 6 to version 7
            [&]() {
                //DigiDollar activated on mainnet at block 23,869,440.  These three tables hold
                //everything we index for it.  ddSyncHeight starts below the activation height so
                //ChainAnalyzer knows it must rewind and rescan the DigiDollar era - see
                //ChainAnalyzer::phaseDigiDollarBackfill().
                char* zErrMsg = nullptr;
                int rc;

                const char* sql =
                        "BEGIN TRANSACTION;"

                        //unspent DigiDollar.  amount is in DigiDollar cents(100 == $1.00).
                        //Keyed on txid/vout rather than including address because a DigiDollar
                        //output has exactly one owner and we look these up by outpoint on spend.
                        "CREATE TABLE IF NOT EXISTS \"ddutxos\" (\"txid\" BLOB NOT NULL, \"vout\" INTEGER NOT NULL, \"address\" TEXT NOT NULL, \"amount\" INTEGER NOT NULL, \"heightCreated\" INTEGER NOT NULL, \"heightDestroyed\" INTEGER, \"spentTXID\" BLOB DEFAULT NULL, PRIMARY KEY(\"txid\",\"vout\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_address ON ddutxos(address, heightDestroyed);"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_heightCreated ON ddutxos(heightCreated);"
                        "CREATE INDEX IF NOT EXISTS idx_ddutxos_heightDestroyed ON ddutxos(heightDestroyed);"

                        //collateral vaults created by mints.  collateral is DGB sats locked,
                        //minted is DigiDollar cents issued against it.
                        "CREATE TABLE IF NOT EXISTS \"ddvaults\" (\"txid\" BLOB NOT NULL, \"vout\" INTEGER NOT NULL, \"address\" TEXT NOT NULL, \"collateral\" INTEGER NOT NULL, \"minted\" INTEGER NOT NULL, \"lockHeight\" INTEGER NOT NULL, \"lockTier\" INTEGER NOT NULL, \"heightCreated\" INTEGER NOT NULL, \"heightRedeemed\" INTEGER, \"redeemedTXID\" BLOB DEFAULT NULL, PRIMARY KEY(\"txid\",\"vout\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_address ON ddvaults(address, heightRedeemed);"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_heightCreated ON ddvaults(heightCreated);"
                        "CREATE INDEX IF NOT EXISTS idx_ddvaults_heightRedeemed ON ddvaults(heightRedeemed);"

                        //oracle price feed.  price is micro USD per DGB exactly as published, and
                        //time is when the oracles sampled it, not the block time.  Roughly two
                        //thirds of blocks republish the commitment for the epoch they fall in, so
                        //this is keyed on epoch and keeps the first sighting - one row per 40
                        //blocks, about 13k rows a year, rather than one row per block.  height is
                        //the block we first saw it in and is what the reorg path deletes on.
                        "CREATE TABLE IF NOT EXISTS \"ddoracle\" (\"epoch\" INTEGER NOT NULL, \"height\" INTEGER NOT NULL, \"price\" INTEGER NOT NULL, \"time\" INTEGER NOT NULL, \"participants\" INTEGER NOT NULL, PRIMARY KEY(\"epoch\"));"
                        "CREATE INDEX IF NOT EXISTS idx_ddoracle_height ON ddoracle(height);"

                        "INSERT OR IGNORE INTO \"flags\" VALUES (\"ddSyncHeight\",0);"
                        "UPDATE \"flags\" set \"value\"=7 WHERE \"key\"=\"dbVersion\";"
                        "COMMIT;";
                rc = sqlite3_exec(_db, sql, Database::defaultCallback, nullptr, &zErrMsg);
                if (rc != SQLITE_OK) {
                    //name the real sqlite error - a bare "Table creation failed" told an operator
                    //nothing about WHICH statement or WHY, same as the fresh-create path above
                    std::string err = (zErrMsg != nullptr) ? zErrMsg : "unknown sqlite error";
                    sqlite3_free(zErrMsg);
                    throw exceptionFailedToCreateTable("Table creation failed (rc=" + std::to_string(rc) + "): " + err);
                }
            },


            //Unknown Data table


            //Encrypted keys table


            /*  To modify table structure place a comma after the last } above and then place the bellow code.
         *
            //Define what is changed from version x to version x+1
            [&]() {
                //put all code needed to modify table structure.
                //dont forget to include at the end
                //"UPDATE \"flags\" set \"value\"=x+1 WHERE \"key\"=\"dbVersion\";"
                //x+1 above is equal to the value in comment above and should be replaced with actual integer value
            }
         */
    };

    ///IF ADDING ANY MORE TABLES MAKE SURE YOU UPDATE reset();

    // Bring the database structure up to the current version.
    //
    // A fresh database (version 0) is built complete by lambdaFunctions[0], which then sets
    // skipUpToVersion so the per-version migrations are not replayed over what it just made.
    // An existing database starts at its own version and walks every migration from there.
    //
    // The test is on `i`, not on the loop-invariant `dbVersionNumber` it used to compare.
    // Both behave identically - skipUpToVersion only ever moves inside lambdaFunctions[0],
    // which only runs when dbVersionNumber is 0 - but a condition that cannot change inside
    // its own loop reads like a bug, and this is the function that just produced a real one.
    for (unsigned int i = dbVersionNumber; i < lambdaFunctions.size(); ++i) {
        if (i >= skipUpToVersion) lambdaFunctions[i]();
    }
}



/*
██╗███╗   ██╗██╗████████╗██╗ █████╗ ██╗     ██╗███████╗███████╗
██║████╗  ██║██║╚══██╔══╝██║██╔══██╗██║     ██║╚══███╔╝██╔════╝
██║██╔██╗ ██║██║   ██║   ██║███████║██║     ██║  ███╔╝ █████╗
██║██║╚██╗██║██║   ██║   ██║██╔══██║██║     ██║ ███╔╝  ██╔══╝
██║██║ ╚████║██║   ██║   ██║██║  ██║███████╗██║███████╗███████╗
╚═╝╚═╝  ╚═══╝╚═╝   ╚═╝   ╚═╝╚═╝  ╚═╝╚══════╝╚═╝╚══════╝╚══════╝
 */

/**
 * Pre creates the sql statements so they can be executed faster
 */
void Database::initializeClassValues() {
    //add performance indexes for rewinding
    addPerformanceIndex("assets", "heightCreated");
    addPerformanceIndex("assets", "heightCreated");
    addPerformanceIndex("blocks", "height");
    addPerformanceIndex("exchange", "height");
    addPerformanceIndex("kyc", "height");
    addPerformanceIndex("kyc", "revoked");
    addPerformanceIndex("utxos", "heightCreated");
    addPerformanceIndex("utxos", "heightDestroyed");
    addPerformanceIndex("votes", "height");

    //covering indexes for hot queries (getAddressHoldings, getAssetHolders, getValidUTXO)
    addPerformanceIndex("utxos", "address", "heightDestroyed", "assetIndex", "amount");
    addPerformanceIndex("utxos", "assetIndex", "heightDestroyed", "address", "amount");



    //statement to find a flag value
    _stmtCheckFlag.prepare(_db, "SELECT value FROM flags WHERE key LIKE ?;");

    //statement to set a flag value
    _stmtSetFlag.prepare(_db, "INSERT INTO flags (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value=excluded.value;");

    //statement to get block height
    _stmtGetBlockHeight.prepare(_db, "SELECT height FROM blocks ORDER BY height DESC LIMIT 1;");

    //statement to set block height
    _stmtInsertBlock.prepare(_db, "INSERT OR REPLACE INTO blocks VALUES (?,?,?,?,?);");

    //statement to get block hash
    _stmtGetBlockHash.prepare(_db, "SELECT hash FROM blocks WHERE height=? LIMIT 1;");

    //second half of prune statement.  removes blocks from list that it is no longer possible to roll back to
    _stmtRemoveNonReachable.prepare(_db, "DELETE FROM blocks where height<?;");




    //statement to create UTXO
    _stmtCreateUTXO.prepare(_db, "INSERT OR IGNORE INTO utxos (address,txid,vout,aout,assetIndex,amount,heightCreated,issuance)  VALUES (?,?,?,?,?,?,?,?);");

    //statement to spend UTXO
    _stmtSpendUTXO.prepare(_db, "UPDATE utxos SET heightDestroyed=?, spentTXID=? WHERE txid=? AND vout=?;");

    //statement to get heights for a UTXO
    _stmtGetUTXOHeight.prepare(_db, "SELECT heightCreated, heightDestroyed FROM utxos WHERE txid=? AND vout=? LIMIT 1;");

    //statement to get spending address from UTXO
    _stmtGetSpendingAddress.prepare(_db, "SELECT address FROM utxos WHERE txid=? AND vout=?");

    //statement to prune utxos
    _stmtPruneUTXOs.prepare(_db, "DELETE FROM utxos WHERE heightDestroyed<?;");

    //statement to get funds on a UTXO
    _stmtGetAssetUTXO.prepare(_db, "SELECT address,aout,assetIndex,amount FROM utxos WHERE txid=? AND vout=? ORDER BY aout ASC;");

    //statement to get asset holders
    _stmtGetAssetHolders.prepare(_db, "SELECT address,SUM(amount) FROM utxos WHERE assetIndex=? AND heightDestroyed IS NULL GROUP BY address ORDER BY address LIMIT ? OFFSET ?;");

    //statement to get all assetIndexs on a specific utxo
    _stmtGetAssetIndexOnUTXO.prepare(_db, "SELECT assetIndex FROM utxos WHERE txid=? AND vout=? AND aout IS NOT NULL;");

    //statement to get permanent storage paid on a specific transaction
    _stmtGetPermanentPaid.prepare(_db, "SELECT amount,heightCreated FROM utxos where txid=? and address=? and aout is null;");

    //statement to get number of assets that exist
    _stmtGetTotalAssetCounta.prepare(_db, "SELECT sum(amount) FROM utxos where assetIndex=? and heightDestroyed is null;");
    _stmtGetTotalAssetCountb.prepare(_db, "SELECT sum(u.amount) as totalAmount\n"
                                          "FROM utxos u\n"
                                          "JOIN assets a ON u.assetIndex = a.assetIndex\n"
                                          "WHERE a.assetId = ? AND u.heightDestroyed IS NULL;");
    addPerformanceIndex("utxos", "assetIndex", "heightDestroyed");
    addPerformanceIndex("assets", "assetId");

    //statement to get number of assets that exist
    _stmtGetOriginalAssetCounta.prepare(_db, "SELECT sum(amount) FROM utxos where assetIndex=? and issuance=1;");
    _stmtGetOriginalAssetCountb.prepare(_db, "SELECT sum(u.amount) as totalAmount\n"
                                             "FROM utxos u\n"
                                             "JOIN assets a ON u.assetIndex = a.assetIndex\n"
                                             "WHERE a.assetId = ? AND u.issuance=1;");
    addPerformanceIndex("utxos", "assetIndex", "issuance");
    addPerformanceIndex("assets", "assetId");

    //statement to get issuance txids
    _stmtGetAssetIssuanceTXIDs.prepare(_db, "SELECT u.assetIndex, u.txid, sum(u.amount) as amount, u.heightCreated, a.cid\n"
                                            "FROM utxos u\n"
                                            "JOIN assets a ON u.assetIndex = a.assetIndex\n"
                                            "WHERE a.assetId = ? AND issuance = 1\n"
                                            "GROUP BY u.assetIndex\n"
                                            "ORDER BY u.heightCreated ASC");

    //statement to get tx history
    _stmtGetAssetTxHistorya.prepare(_db, "SELECT txid\n"
                                         "FROM (\n"
                                         //"    -- Select txids where the asset was received\n"
                                         "    SELECT u.txid, u.heightCreated AS height\n"
                                         "    FROM utxos u\n"
                                         "    WHERE u.assetIndex = ?\n"
                                         "    UNION\n"
                                         //"    -- Select txids where the asset was spent\n"
                                         "    SELECT u.spentTXID AS txid, u.heightDestroyed AS height\n"
                                         "    FROM utxos u\n"
                                         "    WHERE u.assetIndex = ? AND u.spentTXID IS NOT NULL\n"
                                         "    UNION\n"
                                         //"    -- find txid that created the asset"
                                         "    SELECT u2.spentTXID AS txid, u2.heightCreated AS height\n"
                                         "    FROM utxos u1\n"
                                         "    JOIN utxos u2 ON u1.txid = u2.spentTXID\n"
                                         "    WHERE u1.assetIndex = ? AND u1.issuance = 1 AND u2.spentTXID IS NOT NULL\n"
                                         ") GROUP BY txid\n"
                                         "ORDER BY height ASC;");
    _stmtGetAssetTxHistoryb.prepare(_db, "SELECT txid\n"
                                         "FROM (\n"
                                         //"    -- Select txids where the asset was received\n"
                                         "    SELECT u.txid, u.heightCreated AS height\n"
                                         "    FROM utxos u\n"
                                         "    JOIN assets a ON u.assetIndex = a.assetIndex\n"
                                         "    WHERE a.assetId = ?\n"
                                         "    UNION\n"
                                         //"    -- Select txids where the asset was spent\n"
                                         "    SELECT u.spentTXID AS txid, u.heightDestroyed AS height\n"
                                         "    FROM utxos u\n"
                                         "    JOIN assets a ON u.assetIndex = a.assetIndex\n"
                                         "    WHERE a.assetId = ? AND u.spentTXID IS NOT NULL\n"
                                         "    UNION\n"
                                         //"    -- find txid that created the asset"
                                         "    SELECT u2.spentTXID AS txid, u2.heightCreated AS height\n"
                                         "    FROM utxos u1\n"
                                         "    JOIN utxos u2 ON u1.txid = u2.spentTXID\n"
                                         "    JOIN assets a ON u1.assetIndex = a.assetIndex\n"
                                         "    WHERE a.assetId = ? AND u1.issuance = 1 AND u2.spentTXID IS NOT NULL\n"
                                         ") GROUP BY txid\n"
                                         "ORDER BY height ASC;");
    //The ddutxos arms are not redundant with the utxos arms.  A DigiDollar output holds 0 DGB and
    //no DigiAssets, so with storenonassetutxo=0 it never reaches the utxos table at all and an
    //address whose only activity is DigiDollar would otherwise report an empty history.
    _stmtGetAddressTxHistory.prepare(_db, "SELECT tx\n"
                                          "FROM (\n"
                                          "    SELECT * FROM (\n"
                                          "        SELECT txid AS tx, heightCreated AS height\n"
                                          "        FROM utxos\n"
                                          "        WHERE address=? AND heightCreated >=? AND heightCreated <=?\n"
                                          "        LIMIT ?\n"
                                          "    )\n"
                                          "    UNION\n"
                                          "    SELECT * FROM (\n"
                                          "        SELECT spentTXID AS tx, heightDestroyed AS height\n"
                                          "        FROM utxos\n"
                                          "        WHERE address=? AND spentTXID IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ?\n"
                                          "        LIMIT ?\n"
                                          "    )\n"
                                          "    UNION\n"
                                          "    SELECT * FROM (\n"
                                          "        SELECT txid AS tx, heightCreated AS height\n"
                                          "        FROM ddutxos\n"
                                          "        WHERE address=? AND heightCreated >=? AND heightCreated <=?\n"
                                          "        LIMIT ?\n"
                                          "    )\n"
                                          "    UNION\n"
                                          "    SELECT * FROM (\n"
                                          "        SELECT spentTXID AS tx, heightDestroyed AS height\n"
                                          "        FROM ddutxos\n"
                                          "        WHERE address=? AND spentTXID IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ?\n"
                                          "        LIMIT ?\n"
                                          "    )\n"
                                          ")\n"
                                          "ORDER BY height ASC\n"
                                          "LIMIT ?;");
    addPerformanceIndex("utxos", "address", "heightCreated");
    addPerformanceIndex("utxos", "address", "heightDestroyed", "spentTXID");

    //statements to get asset holdings
    //HAVING SUM(amount)>0: a DigiDollar output is a taproot output holding 0 DGB on a real
    //address, so with storenonassetutxo=1 it lands here as assetIndex 1 amount 0 and the group by
    //would report "this address holds 0 DigiByte" as an entry.  Nothing before DigiDollar could
    //produce an addressed zero value output - OP_RETURNs carry no address and everything else
    //carries at least dust - so this is new.  A zero balance means the same thing as no entry,
    //which is how every other address already behaves.
    _stmtGetAddressHoldings.prepare(_db, "SELECT assetIndex,SUM(amount) FROM utxos WHERE heightDestroyed IS NULL AND address=? GROUP BY assetIndex HAVING SUM(amount)>0");
    addPerformanceIndex("utxos", "address", "heightDestroyed", "assetIndex");

    //statement to get valid utxos for a given address
    _stmtGetValidUTXO.prepare(_db, "SELECT `txid`,`vout`,`aout`,`assetIndex`,`amount` FROM utxos WHERE heightDestroyed IS NULL AND address=? AND heightCreated>=? AND heightCreated<=? ORDER BY txid ASC, vout ASC, aout ASC;");

    //get all address changes within a time period
    _stmtGetAddressChangesDuringPeriod.prepare(_db,
                                               "SELECT "
                                               "    address, "
                                               "    SUM(CASE "
                                               "            WHEN "
                                               "                assetIndex = 1 AND "
                                               "                heightCreated >= ? AND heightCreated <= ? "
                                               "            THEN amount "
                                               "            ELSE 0 "
                                               "        END) - "
                                               "    SUM(CASE "
                                               "            WHEN "
                                               "                assetIndex = 1 AND "
                                               "                heightDestroyed IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ? "
                                               "            THEN amount "
                                               "            ELSE 0 "
                                               "        END) AS sumDigiByte, "

                                               "    SUM(CASE "
                                               "            WHEN "
                                               "                assetIndex > 1 AND "
                                               "                heightCreated >= ? AND heightCreated <= ? "
                                               "            THEN amount "
                                               "            ELSE 0 "
                                               "        END) - "
                                               "    SUM(CASE "
                                               "            WHEN "
                                               "                assetIndex > 1 AND "
                                               "                heightDestroyed IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ? "
                                               "            THEN amount "
                                               "            ELSE 0 "
                                               "        END) AS sumAssets, "

                                               "    MAX(CASE "
                                               "            WHEN heightDestroyed IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ? "
                                               "            THEN 1 "
                                               "            ELSE 0 "
                                               "        END) as spent "
                                               "FROM utxos "
                                               "WHERE "
                                               "    (heightCreated >= ? AND heightCreated <= ?) OR "
                                               "    (heightDestroyed IS NOT NULL AND heightDestroyed >= ? AND heightDestroyed <= ?) "
                                               "GROUP BY "
                                               "   address;");




    //statement to get a list of the last n blocks
    _stmtGetLastBlocks.prepare(_db, "SELECT height, hash, time, algo FROM blocks WHERE height<=? ORDER BY height DESC LIMIT ?");

    //statement to check if exchange watch address
    _stmtIsWatchAddress.prepare(_db, "SELECT address FROM exchangeWatch WHERE address=?;");

    //statement to add exchange watch address
    _stmtAddWatchAddress.prepare(_db, "INSERT OR IGNORE INTO exchangeWatch VALUES (?);");


    //statement to insert new exchange rate
    _stmtAddExchangeRate.prepare(_db, "INSERT OR REPLACE INTO exchange VALUES (?,?,?,?);");

    //statement used when a second EXCHANGE_PUBLISH tx in the same block updates the same
    //address/index pair - the primary key(address,index,height) collides, so instead of
    //crashing we let the later transaction in the block win
    _stmtReplaceExchangeRate.prepare(_db, "UPDATE exchange SET value=? WHERE address=? AND [index]=? AND height=?;");

    //statement to get current exchange rates(all rates).  Written as a MAX(height) per group
    //join rather than a ROW_NUMBER() window function - the window function forces SQLite to
    //materialize and number every matching row(all of history on a synced node, millions of
    //rows) before it can filter row_number=1, which measured 10-30+ seconds on a real chain.
    //The join lets the inner query use the index below as a covering scan for the aggregate
    //and the outer lookup hit the table's own primary key, ~18x faster in testing.
    _stmtExchangeRatesAtHeight.prepare(_db, "SELECT e.[height], e.[address], e.[index], e.[value]\n"
                                            "FROM exchange e\n"
                                            "JOIN (\n"
                                            "  SELECT [address], [index], MAX([height]) AS [height]\n"
                                            "  FROM exchange\n"
                                            "  WHERE height <= ?\n"
                                            "  GROUP BY [address], [index]\n"
                                            ") m ON e.[address] = m.[address] AND e.[index] = m.[index] AND e.[height] = m.[height];");
    addPerformanceIndex("exchange", "address", "index", "height DESC");

    //statement to delete exchange rates bellow a specific height
    _stmtPruneExchangeRate.prepare(_db, "DELETE FROM exchange WHERE height<?;");

    //statement to get accepted exchange rate at a specific height
    _stmtGetValidExchangeRate.prepare(_db, "SELECT value, height FROM exchange WHERE height<? AND address=? AND [index]=? ORDER BY height DESC;");

    //statement to get current exchange rate(1 rate)
    _stmtGetCurrentExchangeRate.prepare(_db, "SELECT value FROM exchange WHERE address=? AND [index]=? ORDER BY height DESC LIMIT 1;");


    //DigiDollar statements
    //OR REPLACE on the create paths so re-processing a block after an unclean shutdown is
    //idempotent, matching how the block repair step at startup expects to be able to redo work
    _stmtCreateDDUTXO.prepare(_db, "INSERT OR REPLACE INTO ddutxos (txid,vout,address,amount,heightCreated,heightDestroyed,spentTXID) VALUES (?,?,?,?,?,NULL,NULL);");
    _stmtSpendDDUTXO.prepare(_db, "UPDATE ddutxos SET heightDestroyed=?, spentTXID=? WHERE txid=? AND vout=?;");
    _stmtGetDDUTXO.prepare(_db, "SELECT amount FROM ddutxos WHERE txid=? AND vout=? AND heightDestroyed IS NULL;");
    _stmtGetDDBalance.prepare(_db, "SELECT COALESCE(SUM(amount),0) FROM ddutxos WHERE address=? AND heightDestroyed IS NULL;");
    _stmtGetDDUTXOs.prepare(_db, "SELECT txid,vout,amount,heightCreated FROM ddutxos WHERE address=? AND heightDestroyed IS NULL ORDER BY heightCreated ASC;");

    _stmtCreateDDVault.prepare(_db, "INSERT OR REPLACE INTO ddvaults (txid,vout,address,collateral,minted,lockHeight,lockTier,heightCreated,heightRedeemed,redeemedTXID) VALUES (?,?,?,?,?,?,?,?,NULL,NULL);");
    _stmtRedeemDDVault.prepare(_db, "UPDATE ddvaults SET heightRedeemed=?, redeemedTXID=? WHERE txid=? AND vout=?;");
    _stmtGetDDVault.prepare(_db, "SELECT minted FROM ddvaults WHERE txid=? AND vout=? AND heightRedeemed IS NULL;");
    //second bind is an include-redeemed toggle so one statement serves both callers
    _stmtGetDDVaults.prepare(_db, "SELECT txid,vout,collateral,minted,lockHeight,lockTier,heightCreated,heightRedeemed IS NOT NULL FROM ddvaults WHERE address=? AND (heightRedeemed IS NULL OR ?=1) ORDER BY heightCreated ASC;");

    //OR IGNORE: every block in an epoch republishes the same consensus commitment, keep the first
    _stmtAddDDRate.prepare(_db, "INSERT OR IGNORE INTO ddoracle (epoch,height,price,time,participants) VALUES (?,?,?,?,?);");
    _stmtGetDDRateAtHeight.prepare(_db, "SELECT height,epoch,price,time,participants FROM ddoracle WHERE height<=? ORDER BY height DESC LIMIT 1;");
    _stmtGetDDRateHistory.prepare(_db, "SELECT height,epoch,price,time,participants FROM ddoracle WHERE height>=? AND height<=? ORDER BY height ASC LIMIT ?;");
    _stmtGetDDRateLatest.prepare(_db, "SELECT height,epoch,price,time,participants FROM ddoracle ORDER BY height DESC LIMIT 1;");
    _stmtGetDDLastEpoch.prepare(_db, "SELECT COALESCE(MAX(epoch),0) FROM ddoracle;");


    //statement to insert new kyc record
    _stmtAddKYC.prepare(_db, "INSERT OR IGNORE INTO kyc VALUES (?,?,?,?,?,NULL);");

    //statement to revoke kyc record
    _stmtRevokeKYC.prepare(_db, "UPDATE kyc SET revoked=? WHERE address=?;");

    //statement to revoke kyc record
    _stmtGetKYC.prepare(_db, "SELECT country,name,hash,height,revoked FROM kyc WHERE address=?;");


    //statement to get total votes at specific height
    _stmtGetVoteCountAtHeight.prepare(_db, "SELECT assetIndex,address,SUM([count]),MAX([height]) FROM votes WHERE height<? GROUP BY assetIndex,address;");

    //statement to prune votes
    _stmtPruneVote.prepare(_db, "DELETE FROM votes WHERE height<?;");

    //statement to record votes
    _stmtAddVote.prepare(_db, "INSERT INTO votes (assetIndex, address, height, count) VALUES (?, ?, ?, ?) ON CONFLICT (assetIndex, address, height) DO UPDATE SET count=count+?;");

    //statement to get vote counts for an asset
    _stmtGetVoteCount.prepare(_db, "SELECT address,SUM([count]) FROM votes WHERE assetIndex=? GROUP BY address;");

    //statement to add asset
    _stmtAddAsset.prepare(_db, "INSERT OR IGNORE INTO assets (assetId, issueAddress, cid, rules, heightCreated, heightUpdated, expires) VALUES (?, ?, ?, ?, ?, ?, ?);");

    //statement to update asset(aggregable only)
    _stmtUpdateAsset.prepare(_db, "UPDATE assets SET heightUpdated=?, cid=?, rules=?, expires=? WHERE assetIndex=?");

    //statement to get assetIndex(don't use for non-aggregable)
    _stmtGetAssetIndex.prepare(_db, "SELECT assetIndex FROM assets WHERE assetId=?");

    //statement to get assets ordered by issuance height
    _stmtGetLastAssetIssued.prepare(_db, "SELECT assetIndex, assetId, cid, heightCreated FROM assets WHERE assetIndex <= ? ORDER BY assetIndex DESC LIMIT ?;");

    //statement to get assets ordered by issuance height
    _stmtGetAssetIDsOrderedByHeight.prepare(_db, "SELECT assetIndex, assetId, cid, heightCreated FROM assets order by heightCreated asc limit ? offset ?;");

    //statement to get height created
    _stmtGetHeightAssetCreated.prepare(_db, "SELECT assetIndex,heightCreated FROM assets WHERE assetId=?");

    //statement to get asset rules
    _stmtGetAssetRules.prepare(_db, "SELECT rules FROM assets WHERE assetId=?");

    //statement to get asset
    _stmtGetAsset.prepare(_db, "SELECT assetId,cid,issueAddress,rules,heightCreated,heightUpdated FROM assets WHERE assetIndex=?");

    //statement to get asset created by an address
    _stmtGetAssetCreateByAddress.prepare(_db, "SELECT assetIndex FROM assets where issueAddress=? order by assetIndex asc;");


    //statement for IPFS
    _stmtGetNextIPFSJob.prepare(_db, "SELECT jobIndex,sync,cid,extra,callback,maxTime FROM ipfs WHERE pause is NULL AND lock is false ORDER BY jobIndex ASC LIMIT 1;");

    _stmtClearNextIPFSJob_a.prepare(_db, "DELETE FROM ipfs WHERE jobIndex=?;");
    _stmtClearNextIPFSJob_b.prepare(_db, "UPDATE ipfs set lock=false WHERE sync=?;");

    _stmtInsertIPFSJob.prepare(_db, "INSERT OR IGNORE INTO ipfs (sync, lock, cid, extra, callback, pause, maxTime) VALUES (?,false,?,?,?,?,?);");

    _stmtSetIPFSPauseSync.prepare(_db, "UPDATE ipfs set pause=?, lock=false WHERE sync=?;");

    _stmtClearIPFSPause.prepare(_db, "UPDATE ipfs set pause=NULL WHERE pause<?;");

    _stmtSetIPFSLockSync.prepare(_db, "UPDATE ipfs set lock=true WHERE sync=?;");

    _stmtSetIPFSPauseJob.prepare(_db, "UPDATE ipfs set pause=?, lock=false WHERE jobIndex=?;");

    _stmtSetIPFSLockJob.prepare(_db, "UPDATE ipfs set lock=true WHERE jobIndex=?;");

    _stmtNumberOfIPFSJobs.prepare(_db, "SELECT count(*) FROM ipfs;");

    //DigiByte Domain statements
    _stmtGetDomainAssetId.prepare(_db, "SELECT assetId,revoked FROM domains WHERE domain=?");

    _stmtAddDomain.prepare(_db, "INSERT OR IGNORE INTO domains VALUES (?,?,false);");

    _stmtRevokeDomain.prepare(_db, "UPDATE domains SET revoked=true WHERE domain=?;");

    _stmtSetDomainMasterAssetId_a.prepare(_db, "UPDATE domainsMasters SET active=false WHERE assetId=?;");
    _stmtSetDomainMasterAssetId_b.prepare(_db, "INSERT OR IGNORE INTO domainsMasters VALUES (?,true);");

    //IPFS Permanent statements
    _stmtInsertPermanent.prepare(_db, "INSERT OR IGNORE INTO pspFiles (cid,poolIndex) VALUES (?,?)");

    _stmtDeletePermanent.prepare(_db, "DELETE FROM pspFiles WHERE cid=? AND poolIndex=?");

    _stmtIsInPermanent.prepare(_db, "SELECT 1 FROM pspFiles WHERE cid=?");

    _stmtRepinAssets.prepare(_db, "INSERT OR IGNORE INTO ipfs (sync, lock, cid, extra, callback, pause, maxTime) SELECT 'pin', 0, cid, '', '', NULL, NULL FROM assets WHERE cid != '';");

    _stmtRepinPermanentSpecific.prepare(_db, "INSERT OR IGNORE INTO ipfs (sync, lock, cid, extra, callback, pause, maxTime) SELECT 'pin', 0, cid, '', '', NULL, NULL FROM pspFiles WHERE \"poolIndex\" = ?;");

    _stmtAddAssetToPool.prepare(_db, "INSERT OR IGNORE INTO pspAssets (assetIndex,poolIndex) VALUES (?,?);");

    _stmtIsAssetInPool.prepare(_db, "SELECT 1 FROM \"pspAssets\" WHERE \"assetIndex\" = ? AND \"poolIndex\" = ?;");

    _stmtIsAssetInAPool.prepare(_db, "SELECT poolIndex FROM \"pspAssets\" WHERE \"assetIndex\" = ?;");

    _stmtPSPFileList.prepare(_db, "SELECT cid FROM \"pspFiles\" WHERE \"poolIndex\" = ? GROUP BY cid;");
    addPerformanceIndex("pspFiles", "poolIndex", "cid");

    _stmtPSPFindBadAsset.prepare(_db, "SELECT a.assetIndex, a.cid "
                                      "FROM assets a "
                                      "INNER JOIN pspAssets p ON a.assetIndex = p.assetIndex "
                                      "WHERE a.assetId = ? AND p.poolIndex = ?;");

    _stmtPSPDeleteBadAsset.prepare(_db, "DELETE FROM pspAssets "
                                        "WHERE assetIndex IN ("
                                        "    SELECT a.assetIndex "
                                        "    FROM assets a "
                                        "    INNER JOIN pspAssets p ON a.assetIndex = p.assetIndex "
                                        "    WHERE a.assetId = ? AND p.poolIndex = ?"
                                        ");");



    //Statements for unknown table
    _stmtInsertUnknown.prepare(_db, "INSERT OR IGNORE INTO unknown (txid,data) VALUES (?,?);");
    _stmtGetUnknowns.prepare(_db, "SELECT txid, data FROM unknown WHERE 1;");
    _stmtDeleteFromUnknowns.prepare(_db, "DELETE FROM unknown WHERE txid=?;");

    //Statements for encrypted keys table
    _stmtInsertEncryptedKey.prepare(_db, "INSERT OR IGNORE INTO encryptedkeys (address,data) VALUES (?,?);");
    _stmtGetEncryptedKey.prepare(_db, "SELECT data FROM encryptedkeys WHERE address=?;");

    //initialize exchange address watch list
    sqlite3_stmt* stmt1;
    const char* sqlInt10 = "SELECT address FROM exchangeWatch WHERE 1;";
    int rc = sqlite3_prepare_v2(_db, sqlInt10, -1, &stmt1, nullptr);
    if (rc != SQLITE_OK) throw exceptionCreatingStatement();
    for (;;) {
        rc = executeSqliteStepWithRetry(stmt1);
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            throw exceptionFailedSelect();
        }
        _exchangeWatchAddresses.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt1, 0)));
        if (_exchangeWatchAddresses.size() ==
            DIGIBYTECORE_DATABASE_CHAIN_WATCH_MAX) { //check if watch has grown too big to buffer
            _exchangeWatchAddresses.clear();
            break;
        }
    }
    sqlite3_finalize(stmt1);

    //initialize ipfs(remove all non-permanent jobs and any pauses).  Then collapse duplicate
    //pin/unpin jobs and add a unique index so INSERT OR IGNORE really ignores: without it
    //every start re-queued a pin for every file on top of the ones still waiting, and a
    //slow node worked through the same CID several times, each up to the pin timeout.
    char* zErrMsg = nullptr;
    const char* sqlInt11 =
            //one-shot callbacks ("_", "_p<n>") died with the last run, so their jobs go too.
            //(LIKE "_" only matched single character names)
            "DELETE FROM ipfs WHERE substr(callback,1,1)='_';UPDATE ipfs SET pause=NULL,lock=0;"
            "DELETE FROM ipfs WHERE sync IN ('pin','unpin') AND callback='' AND jobIndex NOT IN "
            "(SELECT MIN(jobIndex) FROM ipfs WHERE sync IN ('pin','unpin') AND callback='' GROUP BY sync, cid);"
            "CREATE UNIQUE INDEX IF NOT EXISTS idx_ipfs_pinjob ON ipfs(sync, cid) "
            "WHERE sync IN ('pin','unpin') AND callback='';";
    rc = sqlite3_exec(_db, sqlInt11, Database::defaultCallback, nullptr, &zErrMsg);
    if (rc != SQLITE_OK) {
        sqlite3_free(zErrMsg);
        throw exceptionFailedUpdate();
    }

    //Permanent Storage Pool tables were created without keys, so "INSERT OR IGNORE" never
    //ignored anything: every re-announcement of an asset or file added another identical row,
    //and every lookup by cid or assetIndex was a full table scan.  Collapse the duplicates
    //and add the unique keys those inserts assume.  The unique indexes also serve the
    //lookups by assetIndex and by cid (each is the leading column), so no separate index is
    //needed for those.  Skipped once the indexes exist, so later starts pay nothing.
    if (!indexExists("idx_pspAssets_unique") || !indexExists("idx_pspFiles_unique")) {
        const char* sqlPsp =
                "BEGIN TRANSACTION;"
                "DELETE FROM pspAssets WHERE rowid NOT IN (SELECT MIN(rowid) FROM pspAssets GROUP BY assetIndex, poolIndex);"
                "CREATE UNIQUE INDEX IF NOT EXISTS idx_pspAssets_unique ON pspAssets(assetIndex, poolIndex);"
                "DELETE FROM pspFiles WHERE rowid NOT IN (SELECT MIN(rowid) FROM pspFiles GROUP BY cid, poolIndex);"
                "CREATE UNIQUE INDEX IF NOT EXISTS idx_pspFiles_unique ON pspFiles(cid, poolIndex);"
                "COMMIT;";
        rc = sqlite3_exec(_db, sqlPsp, Database::defaultCallback, nullptr, &zErrMsg);
        if (rc != SQLITE_OK) {
            std::string err = zErrMsg ? zErrMsg : sqlite3_errmsg(_db);
            sqlite3_free(zErrMsg);
            zErrMsg = nullptr;
            sqlite3_exec(_db, "ROLLBACK;", nullptr, nullptr, nullptr);
            throw exceptionFailedToCreateTable("Permanent Storage Pool index upgrade failed (rc=" + std::to_string(rc) + "): " + err);
        }
    }

    //remove non-permanent IPFS callbacks and pauses from ram
    {
        std::lock_guard<std::mutex> pausedLock(_ipfsPausedMutex);
        _ipfsCurrentlyPaused.clear();
    }
    {
        std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
        auto it = ipfsCallbacks().begin();
        while (it != ipfsCallbacks().end()) {
            if (it->first[0] == '_') {
                it = ipfsCallbacks().erase(it);
            } else {
                ++it;
            }
        }
    }

    //get master domain asset
    sqlite3_stmt* stmt3;
    const char* sqlInt12 = "SELECT assetId,active FROM domainsMasters";
    rc = sqlite3_prepare_v2(_db, sqlInt12, -1, &stmt3, nullptr);
    if (rc != SQLITE_OK) throw exceptionCreatingStatement();
    string last;
    while (executeSqliteStepWithRetry(stmt3) == SQLITE_ROW) {
        string assetId = reinterpret_cast<const char*>(sqlite3_column_text(stmt3, 0));
        bool active = sqlite3_column_int(stmt3, 1);
        if (active) {
            last = assetId;
        } else {
            _masterDomainAssetId.push_back(assetId);
        }
    }
    _masterDomainAssetId.push_back(last);
    sqlite3_finalize(stmt3);
}


/*
 ██████╗ ██████╗ ███╗   ██╗███████╗████████╗██████╗ ██╗   ██╗ ██████╗████████╗ ██████╗ ██████╗
██╔════╝██╔═══██╗████╗  ██║██╔════╝╚══██╔══╝██╔══██╗██║   ██║██╔════╝╚══██╔══╝██╔═══██╗██╔══██╗
██║     ██║   ██║██╔██╗ ██║███████╗   ██║   ██████╔╝██║   ██║██║        ██║   ██║   ██║██████╔╝
██║     ██║   ██║██║╚██╗██║╚════██║   ██║   ██╔══██╗██║   ██║██║        ██║   ██║   ██║██╔══██╗
╚██████╗╚██████╔╝██║ ╚████║███████║   ██║   ██║  ██║╚██████╔╝╚██████╗   ██║   ╚██████╔╝██║  ██║
 ╚═════╝ ╚═════╝ ╚═╝  ╚═══╝╚══════╝   ╚═╝   ╚═╝  ╚═╝ ╚═════╝  ╚═════╝   ╚═╝    ╚═════╝ ╚═╝  ╚═╝
 */




/**
 * Opens the database
 * if file does not exist will create it
 * Possible Errors:
 *  exceptionFailedToOpen,
 *  exceptionFailedInsert,
 *  exceptionFailedToCreateTable
 * @param fileName
 */
Database::Database(const string& newFileName) {
    bool firstRun = !utils::fileExists(newFileName);
    _fileName = newFileName;

    //open database
    int rc;
    rc = sqlite3_open_v2(newFileName.c_str(), &_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc) {
        if (_db) { sqlite3_close_v2(_db); _db = nullptr; }
        throw exceptionFailedToOpen();
    }

    //configure SQLite performance pragmas
    sqlite3_busy_timeout(_db, 5000); //5 second busy timeout instead of manual retry
    sqlite3_exec(_db, "PRAGMA journal_mode = WAL;", nullptr, nullptr, nullptr);
    sqlite3_wal_autocheckpoint(_db, 0); //disable auto-checkpoint on main connection (it would fail with SQLITE_LOCKED due to active cursors)

    //open a second connection dedicated to WAL checkpointing
    //a same-connection checkpoint returns SQLITE_LOCKED whenever any prepared statement
    //has an active cursor (stepped but not reset).  With 10+ IPFS/RPC threads constantly
    //querying, there is almost always an active cursor, so same-connection checkpoints
    //silently fail every time.  A second connection avoids this entirely.
    rc = sqlite3_open_v2(newFileName.c_str(), &_dbCheckpoint, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc) {
        if (_dbCheckpoint) { sqlite3_close_v2(_dbCheckpoint); _dbCheckpoint = nullptr; }
        if (_db) { sqlite3_close_v2(_db); _db = nullptr; }
        throw exceptionFailedToOpen();
    }
    sqlite3_busy_timeout(_dbCheckpoint, 5000);
    sqlite3_exec(_dbCheckpoint, "PRAGMA journal_mode = WAL;", nullptr, nullptr, nullptr); //must match main connection
    sqlite3_exec(_db, "PRAGMA synchronous = FULL;", nullptr, nullptr, nullptr);
    sqlite3_exec(_db, "PRAGMA cache_size = -65536;", nullptr, nullptr, nullptr); //64MB page cache
#if INTPTR_MAX == INT64_MAX
    sqlite3_exec(_db, "PRAGMA mmap_size = 268435456;", nullptr, nullptr, nullptr); //256MB mmap on 64-bit
#else
    sqlite3_exec(_db, "PRAGMA mmap_size = 33554432;", nullptr, nullptr, nullptr); //32MB mmap on 32-bit
#endif

    // On ANY failure below, close the handle before rethrowing so the caller can
    // rename/rebuild the file (an open handle would block that on Windows).
    try {
        if (firstRun) {
            buildTables();
        } else {
            // "File exists" does NOT mean "healthy". A crash/power loss during the
            // relaxed-durability catch-up can leave chain.db half-built or torn.
            // 1) Reject a structurally corrupt file - the caller rebuilds it.
            if (!isStructurallySound()) throw exceptionFailedToOpen();

            // 2) Read the schema version DEFENSIVELY. A missing flags table / row,
            //    or value 0, means the DB was never finished. Rather than run
            //    buildTables(0) - which would collide on the existing 'assets'
            //    table and FATAL - drop what's there and rebuild it cleanly.
            unsigned int dbVersion = 0;
            bool coherent = false;
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(_db, "SELECT `value` FROM `flags` WHERE `key`='dbVersion';", -1, &stmt, nullptr) == SQLITE_OK) {
                if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
                    dbVersion = (unsigned int) sqlite3_column_int(stmt, 0);
                    coherent = (dbVersion > 0);
                }
            }
            sqlite3_finalize(stmt);

            if (!coherent) {
                Log::GetInstance()->addMessage(
                        "chain.db was incomplete (no valid dbVersion) - rebuilding it in place. "
                        "This is safe: chain.db is re-derivable, so the node re-scans assets from the blockchain.",
                        Log::WARNING);
                dropAllTables();
                buildTables();          // fresh build (dbVersion defaults to 0)
            } else {
                buildTables(dbVersion); // normal path / version migration
            }
        }
        dsEnsureTables();
        initializeClassValues();
    } catch (...) {
        if (_dbCheckpoint) { sqlite3_close_v2(_dbCheckpoint); _dbCheckpoint = nullptr; }
        if (_db) { sqlite3_close_v2(_db); _db = nullptr; }
        throw;
    }
}

// Runs PRAGMA quick_check - a fast structural scan. Returns true only if sqlite
// reports "ok"; a torn/corrupt file returns false so the caller can rebuild.
bool Database::isStructurallySound() {
    sqlite3_stmt* stmt = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(_db, "PRAGMA quick_check;", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* res = sqlite3_column_text(stmt, 0);
            ok = (res != nullptr && std::string(reinterpret_cast<const char*>(res)) == "ok");
        }
    }
    sqlite3_finalize(stmt);
    return ok;
}

// Drops every table this schema builds so buildTables() can recreate a clean
// schema in place. Used to recover an incomplete/incoherent chain.db without
// forcing the user to delete the file by hand. Dynamic Stats_* tables are left
// alone (they are regenerated and never collide with buildTables()).
void Database::dropAllTables() {
    static const char* const tables[] = {
            "assets", "blocks", "exchange", "exchangeWatch", "flags", "kyc", "utxos",
            "votes", "ipfs", "pspFiles", "pspAssets", "domains", "domainsMasters",
            "unknown", "encryptedkeys", "dsanchor", "dsidentity"};
    char* zErrMsg = nullptr;
    sqlite3_exec(_db, "BEGIN TRANSACTION;", nullptr, nullptr, &zErrMsg);
    sqlite3_free(zErrMsg);
    zErrMsg = nullptr;
    for (const char* t: tables) {
        std::string sql = std::string("DROP TABLE IF EXISTS \"") + t + "\";";
        sqlite3_exec(_db, sql.c_str(), nullptr, nullptr, &zErrMsg);
        sqlite3_free(zErrMsg);
        zErrMsg = nullptr;
    }
    sqlite3_exec(_db, "COMMIT;", nullptr, nullptr, &zErrMsg);
    sqlite3_free(zErrMsg);
}

Database::~Database() {
    if (_dbCheckpoint) sqlite3_close_v2(_dbCheckpoint);
    sqlite3_close_v2(_db);

}

/*
██████╗ ███████╗██████╗ ███████╗ ██████╗ ██████╗ ███╗   ███╗ █████╗ ███╗   ██╗ ██████╗███████╗
██╔══██╗██╔════╝██╔══██╗██╔════╝██╔═══██╗██╔══██╗████╗ ████║██╔══██╗████╗  ██║██╔════╝██╔════╝
██████╔╝█████╗  ██████╔╝█████╗  ██║   ██║██████╔╝██╔████╔██║███████║██╔██╗ ██║██║     █████╗
██╔═══╝ ██╔══╝  ██╔══██╗██╔══╝  ██║   ██║██╔══██╗██║╚██╔╝██║██╔══██║██║╚██╗██║██║     ██╔══╝
██║     ███████╗██║  ██║██║     ╚██████╔╝██║  ██║██║ ╚═╝ ██║██║  ██║██║ ╚████║╚██████╗███████╗
╚═╝     ╚══════╝╚═╝  ╚═╝╚═╝      ╚═════╝ ╚═╝  ╚═╝╚═╝     ╚═╝╚═╝  ╚═╝╚═╝  ╚═══╝ ╚═════╝╚══════╝
 */


/**
 * If you have multiple write transactions going to database before any reads running this
 * first, do your transactions than run endTransaction() will significantly speed up the
 * time it takes to make all the transactions
 */
void Database::startTransaction() {
    if (_transactionDepth == 0) {
        //keep every other thread's writes out of this transaction (see _txGateMutex)
        txGateEnter();
        char* zErrMsg = nullptr;
        int rc = sqlite3_exec(_db, "BEGIN TRANSACTION", nullptr, nullptr, &zErrMsg);
        if (rc != SQLITE_OK) {
            if (zErrMsg) sqlite3_free(zErrMsg);
            txGateLeave();
            throw exceptionFailedSQLCommand();
        }
    }
    _transactionDepth++;
}

namespace {
    //how many OutsideWrite tokens this thread holds, so a guarded method that calls another
    //(removeFromPermanent -> addIPFSJob) does not wait on a gate its own token is holding open
    thread_local unsigned int t_outsideWriteDepth = 0;
}

/**
 * Takes the write gate for a transaction on this thread: waits for writes other threads
 * already have in flight to finish (new ones are held back while it waits, so a steady
 * stream of IPFS jobs can't starve the analyzer), then marks the gate held.
 */
void Database::txGateEnter() {
    std::unique_lock<std::mutex> lk(_txGateMutex);
    _txWaiting++;
    _txGateCv.wait(lk, [this] { return (_outsideWriters == 0) && !_txOpen; });
    _txWaiting--;
    _txOpen = true;
    _txOwner = std::this_thread::get_id();
}

/**
 * Releases the write gate once the transaction has been committed or rolled back.
 */
void Database::txGateLeave() {
    {
        std::lock_guard<std::mutex> lk(_txGateMutex);
        _txOpen = false;
        _txOwner = std::thread::id();
    }
    _txGateCv.notify_all();
}

Database::OutsideWrite::OutsideWrite(Database& db, int maxWaitMs) : _db(db) {
    if (t_outsideWriteDepth > 0) { //this thread is already inside a guarded write
        _acquired = true;
        return;
    }
    std::unique_lock<std::mutex> lk(db._txGateMutex);
    if (db._txOpen && (db._txOwner == std::this_thread::get_id())) {
        _acquired = true; //the transaction's own thread: the write belongs in it
        return;
    }
    auto gateFree = [&db] { return !db._txOpen && (db._txWaiting == 0); };
    if (maxWaitMs >= 0) {
        if (!db._txGateCv.wait_for(lk, std::chrono::milliseconds(maxWaitMs), gateFree)) return; //not acquired - caller retries later
    } else {
        db._txGateCv.wait(lk, gateFree);
    }
    db._outsideWriters++;
    t_outsideWriteDepth++;
    _acquired = true;
    _counted = true;
}

Database::OutsideWrite::~OutsideWrite() {
    if (!_counted) return;
    t_outsideWriteDepth--;
    {
        std::lock_guard<std::mutex> lk(_db._txGateMutex);
        _db._outsideWriters--;
    }
    _db._txGateCv.notify_all();
}

/**
 * Finishes the batch transaction.  Only actually commits when the outermost
 * transaction ends, allowing nested startTransaction/endTransaction calls.
 */
void Database::endTransaction() {
    if (_transactionDepth <= 0) return; // guard against unmatched calls
    if (_transactionDepth == 1) {
        //outermost transaction — actually commit
        char* zErrMsg = nullptr;
        int rc = sqlite3_exec(_db, "END TRANSACTION", nullptr, nullptr, &zErrMsg);
        if (rc != SQLITE_OK) {
            std::string errStr = zErrMsg ? zErrMsg : "unknown";
            if (zErrMsg) sqlite3_free(zErrMsg);
            Log::GetInstance()->addMessage("COMMIT failed (rc=" + std::to_string(rc) + "): " + errStr, Log::WARNING);
            //commit failed — rollback to release the transaction so WAL can be checkpointed
            sqlite3_exec(_db, "ROLLBACK", nullptr, nullptr, nullptr);
            _transactionDepth = 0;
            txGateLeave();
            throw exceptionFailedSQLCommand();
        }
        _transactionDepth = 0;
        txGateLeave();
    } else {
        _transactionDepth--;
    }
}

/**
 * Rolls back any in-progress transaction and resets the nesting depth to 0.
 * MUST be called on the recovery path when a block throws MID-transaction:
 * otherwise the BEGIN stays open and _transactionDepth stays >=1, so the next
 * outermost endTransaction never matches depth==1 and NOTHING is ever committed
 * again (silent data loss + unbounded WAL growth) until the process restarts.
 * Only the analyzer thread transacts, so no locking is needed here.
 */
void Database::abortTransaction() {
    if (_transactionDepth == 0) return;                        // nothing open
    sqlite3_exec(_db, "ROLLBACK", nullptr, nullptr, nullptr);  // best-effort; ignore result
    _transactionDepth = 0;
    txGateLeave();
}

/**
 * Flushes the WAL back to the main database file and truncates the WAL.
 * Call periodically during heavy writes to prevent unbounded WAL growth.
 *
 * Strategy: try PASSIVE first (always succeeds, checkpoints what it can),
 * then try TRUNCATE to reset the WAL file.  Avoids RESTART/FULL which hold
 * the connection mutex during busy-wait and deadlock with FULLMUTEX.
 */
void Database::walCheckpoint() {
    int nLog = 0, nCkpt = 0;

    //use the dedicated checkpoint connection to avoid SQLITE_LOCKED from active cursors
    //on the main connection.  PASSIVE always succeeds and checkpoints committed frames.
    int rc = sqlite3_wal_checkpoint_v2(_dbCheckpoint, nullptr, SQLITE_CHECKPOINT_PASSIVE, &nLog, &nCkpt);
    Log* log = Log::GetInstance();
    log->addMessage("WAL checkpoint PASSIVE: rc=" + std::to_string(rc) +
                    " frames=" + std::to_string(nLog) +
                    " checkpointed=" + std::to_string(nCkpt), Log::DEBUG);

    //always attempt TRUNCATE to shrink the WAL file on disk.
    //TRUNCATE is a blocking checkpoint that waits for readers to finish before
    //checkpointing all remaining frames and resetting the WAL file.
    //Without this, the WAL writer pointer never wraps back to the beginning
    //(SQLite only resets the write pointer after a COMPLETE checkpoint) and
    //the WAL grows without bound.  LockedStatement readers are short-lived
    //(microseconds) so the busy_timeout (5s) is more than enough.
    if (rc == SQLITE_OK && nLog > 0) {
        rc = sqlite3_wal_checkpoint_v2(_dbCheckpoint, nullptr, SQLITE_CHECKPOINT_TRUNCATE, &nLog, &nCkpt);
        if (rc == SQLITE_OK) {
            log->addMessage("WAL TRUNCATE succeeded", Log::DEBUG);
        } else {
            log->addMessage("WAL TRUNCATE failed (rc=" + std::to_string(rc) +
                            "), WAL will be retried next checkpoint", Log::DEBUG);
        }
    }
}

/**
 * Turns the database into a single self contained file suitable for sharing as a bootstrap image.
 *
 * In WAL mode a database is really 3 files(chain.db, chain.db-wal, chain.db-shm) and the -wal can
 * hold committed data that is not in the main file yet.  This folds everything back into the main
 * file, switches the file out of WAL mode so no -wal is recreated, then VACUUMs to shrink and
 * defragment the result.  After this the main file on its own is a complete database.
 *
 * Only call after every other thread that could touch the database has been stopped.  Leaving WAL
 * mode needs exclusive access to the file so any other connection will make it fail.
 *
 * VACUUM temporarily needs free disk space roughly equal to the size of the database.
 */

/**
 * disables write verification.  Under WAL mode, NORMAL is nearly as fast as OFF
 * but survives application crashes.  Only OS crash/power failure can lose the last
 * transaction, and the database will never corrupt.
 */
void Database::disableWriteVerification() {
    //Errors are ignored here (see the journal_mode note), so no error text is asked for: the
    //same pointer reused across calls leaked every message but the last.
    sqlite3_exec(_db, "PRAGMA synchronous = OFF", nullptr, nullptr, nullptr);
    // NOTE: journal_mode change fails silently (SQLITE_BUSY) while the dedicated
    // _dbCheckpoint connection is open, so the DB stays in WAL mode here.
    sqlite3_exec(_db, "PRAGMA journal_mode = MEMORY", nullptr, nullptr, nullptr);
    // 256MB page cache keeps UTXO index pages in RAM
    sqlite3_exec(_db, "PRAGMA cache_size = -262144", nullptr, nullptr, nullptr);
    // Store temp tables/indexes in memory
    sqlite3_exec(_db, "PRAGMA temp_store = MEMORY", nullptr, nullptr, nullptr);
    // Memory-map up to 1GB of the DB file for fast reads bypassing syscalls
    sqlite3_exec(_db, "PRAGMA mmap_size = 1073741824", nullptr, nullptr, nullptr);
    _bulkSyncMemory = true; //lowered again by useSteadyStateMemory once caught up
}

/**
 * Restores durable, shareable write settings after a fast catch-up. Used at the
 * chain tip when the operator set verifydatabasewrite=true: the genesis->tip
 * sync ran with relaxed durability (safe - re-derivable), but steady-state
 * operation honors the durability request. Cache and mmap sizes are left to
 * useSteadyStateMemory(), which the analyzer calls at the tip either way.
 */
void Database::enableWriteVerification() {
    sqlite3_exec(_db, "PRAGMA synchronous = FULL", nullptr, nullptr, nullptr);
    sqlite3_exec(_db, "PRAGMA journal_mode = WAL", nullptr, nullptr, nullptr);
    // durability-neutral, and cheap
    sqlite3_exec(_db, "PRAGMA temp_store = MEMORY", nullptr, nullptr, nullptr);
}

/**
 * The 256MB page cache and 1GB mmap disableWriteVerification sets are what make the
 * genesis->tip catch-up fast, but once at the tip the node only touches a few blocks'
 * worth of pages a minute, and the page cache is private memory the process keeps for
 * as long as it runs - on a home PC that also runs DigiByte Core and IPFS.  Go back to
 * the constructor's defaults.  Shrinking cache_size frees the surplus pages; the
 * smaller mmap applies once the connection's current readers finish.
 */
void Database::useSteadyStateMemory() {
    if (!_bulkSyncMemory) return;
    sqlite3_exec(_db, "PRAGMA cache_size = -65536;", nullptr, nullptr, nullptr); //64MB, as the constructor
#if INTPTR_MAX == INT64_MAX
    sqlite3_exec(_db, "PRAGMA mmap_size = 268435456;", nullptr, nullptr, nullptr); //256MB
#else
    sqlite3_exec(_db, "PRAGMA mmap_size = 33554432;", nullptr, nullptr, nullptr); //32MB
#endif
    _bulkSyncMemory = false;
}

/*
██████╗ ███████╗███████╗███████╗████████╗
██╔══██╗██╔════╝██╔════╝██╔════╝╚══██╔══╝
██████╔╝█████╗  ███████╗█████╗     ██║
██╔══██╗██╔══╝  ╚════██║██╔══╝     ██║
██║  ██║███████╗███████║███████╗   ██║
╚═╝  ╚═╝╚══════╝╚══════╝╚══════╝   ╚═╝
 */
/**
 * if there is a roll back that exceeds the pruned history we will need to start all over
 * this function resets all history related tables
 * Possible Errors:
 *  exceptionFailedReset
 */
void Database::reset() {
    char* zErrMsg = nullptr;
    int rc;

    // Wrapped in a single transaction so a failure can't leave the DB half-wiped
    // (reset() runs on deep-reorg recovery). The table is "domainsMasters" - the
    // old "DELETE FROM domainsMaster" (missing the trailing s) hit a non-existent
    // table, so sqlite3_exec stopped there and reset() threw EVERY time, after
    // already deleting the tables before it: recovery bricked + DB corrupted.
    const char* sql = "BEGIN;"
                      "DELETE FROM exchange;"
                      "DELETE FROM exchangeWatch;"
                      "INSERT INTO \"exchangeWatch\" VALUES (\"dgb1qunxh378eltj2jrwza5sj9grvu5xud43vqvudwh\");"
                      "INSERT INTO \"exchangeWatch\" VALUES (\"dgb1qlk3hldeynl3prqw259u8gv0jh7w5nwppxlvt3v\");"
                      "DELETE FROM kyc;"
                      "DELETE FROM utxos;"
                      "DELETE FROM votes;"
                      "DELETE FROM assets WHERE assetIndex>1;"
                      "DELETE FROM blocks WHERE height>1;"
                      "DELETE FROM ipfs;"
                      "DELETE FROM pspFiles;"
                      "DELETE FROM pspAssets;"
                      "DELETE FROM domains;"
                      "DELETE FROM domainsMasters;"
                      "INSERT INTO \"domainsMasters\" VALUES (\"Ua7Bd7UVtrzavSHhpHxHZ2nzS2hGaHXRMT9sqy\",true);"
                      //DigiDollar tables clear with everything else, and ddSyncHeight resets so
                      //the next start re-runs the activation backfill (upstream 1b06828). These
                      //go INSIDE our transaction - reset() runs on deep-reorg recovery and a
                      //failure part-way must not leave the DB half-wiped.
                      "DELETE FROM ddutxos;"
                      "DELETE FROM ddvaults;"
                      "DELETE FROM ddoracle;"
                      "UPDATE \"flags\" set \"value\"=0 WHERE \"key\"=\"ddSyncHeight\";"
                      //DSIP-0001: nothing is committed any more; a new generation tells API
                      //clients that every earlier answer is void
                      "UPDATE \"dsanchor\" SET \"height\"=NULL, \"hash\"=NULL, \"generation\"=\"generation\"+1, \"rewinds\"=\"rewinds\"+1 WHERE \"id\"=1;"
                      //Phase 02.1 (REV-08): a wiped index is a new index instance
                      "UPDATE \"dsidentity\" SET \"value\"=lower(hex(randomblob(16))) WHERE \"key\"='instance';"
                      "COMMIT;";

    //its own transaction, so it takes the write gate like startTransaction does
    bool ownGate = (_transactionDepth == 0);
    if (ownGate) txGateEnter();
    rc = sqlite3_exec(_db, sql, Database::defaultCallback, nullptr, &zErrMsg);

    if (rc != SQLITE_OK) {
        sqlite3_free(zErrMsg);
        sqlite3_exec(_db, "ROLLBACK;", nullptr, nullptr, nullptr); // don't leave a half-reset DB / open tx
        if (ownGate) txGateLeave();
        throw exceptionFailedReset();
    }
    if (ownGate) txGateLeave();
}


/*
 █████╗ ███████╗███████╗███████╗████████╗    ████████╗ █████╗ ██████╗ ██╗     ███████╗
██╔══██╗██╔════╝██╔════╝██╔════╝╚══██╔══╝    ╚══██╔══╝██╔══██╗██╔══██╗██║     ██╔════╝
███████║███████╗███████╗█████╗     ██║          ██║   ███████║██████╔╝██║     █████╗
██╔══██║╚════██║╚════██║██╔══╝     ██║          ██║   ██╔══██║██╔══██╗██║     ██╔══╝
██║  ██║███████║███████║███████╗   ██║          ██║   ██║  ██║██████╔╝███████╗███████╗
╚═╝  ╚═╝╚══════╝╚══════╝╚══════╝   ╚═╝          ╚═╝   ╚═╝  ╚═╝╚═════╝ ╚══════╝╚══════╝
 */

/**
 * Adds or updates an asset
 * returns assetIndex
 */
uint64_t Database::addAsset(const DigiAsset& asset) {
    int rc;
    uint64_t assetIndex = 0;
    string assetId = asset.getAssetId();
    if (asset.isAggregable()) { //hybrid and dispersed never update so skip this leg

        //only 1 asset can exist with the same assetId so if not locked check if already exists
        if (!asset.isLocked()) {

            //get the assetIndex if the asset already exists
            LockedStatement getAssetIndex{_stmtGetAssetIndex};
            getAssetIndex.bindText(1, assetId);
            rc = getAssetIndex.executeStep();
            if (rc == SQLITE_ROW) { //if not found its new so leave assetIndex 0
                assetIndex = getAssetIndex.getColumnInt(0);
            }
        }

        //update existing asset
        if (assetIndex != 0) {
            LockedStatement getUpdateAsset{_stmtUpdateAsset};
            getUpdateAsset.bindInt(1, asset.getHeightUpdated());
            getUpdateAsset.bindText(2, asset.getCID());
            vector<uint8_t> serializedRules;
            serialize(serializedRules, asset.getRules());
            Blob rules{serializedRules};
            getUpdateAsset.bindBlob(3, rules);
            getUpdateAsset.bindInt64(4, asset.getExpiry());
            getUpdateAsset.bindInt64(5, assetIndex);
            rc = getUpdateAsset.executeStep();
            if (rc != SQLITE_DONE) {
                handleSpecialErrors(__LINE__);
                throw exceptionFailedUpdate();
            }
            return assetIndex;
        }
    }

    //insert new asset
    LockedStatement addAsset{_stmtAddAsset};
    addAsset.bindText(1, assetId);
    addAsset.bindText(2, asset.getIssuer().getAddress());
    addAsset.bindText(3, asset.getCID());
    vector<uint8_t> serializedRules;
    serialize(serializedRules, asset.getRules());
    Blob rules{serializedRules};
    addAsset.bindBlob(4, rules);
    addAsset.bindInt(5, asset.getHeightCreated());
    addAsset.bindInt(6, asset.getHeightUpdated()); //will be same as created
    addAsset.bindInt64(7, asset.getExpiry());
    rc = addAsset.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
    return sqlite3_last_insert_rowid(_db);
}

/**
 * gets rules for a specific assetId
 * This function does not work on assets that may have more than 1 assetIndex but there is no reason to call it for those assets
 * @param assetId
 * @return
 */
DigiAssetRules Database::getRules(const string& assetId) {
    LockedStatement getAssetRules{_stmtGetAssetRules};
    getAssetRules.bindText(1, assetId);
    int rc = getAssetRules.executeStep();
    if (rc != SQLITE_ROW) return {};

    vector<uint8_t> serializedRules = getAssetRules.getColumnBlob(0).vector();
    DigiAssetRules rules;
    size_t i = 0;
    deserialize(serializedRules, i, rules);
    return rules;
}

/**
 * Checks if an asset already exists and returns the height it was created if it does.  If it does not exist already returns backupHeight
 * This function does not work on assets that may have more than 1 assetIndex but there is no reason to call it for those assets
 */
unsigned int
Database::getAssetHeightCreated(const string& assetId, unsigned int backupHeight, uint64_t& assetIndex) {
    LockedStatement getHeightAssetCreated{_stmtGetHeightAssetCreated};
    getHeightAssetCreated.bindText(1, assetId);
    int rc = getHeightAssetCreated.executeStep();
    if (rc == SQLITE_ROW) { //if not found its new so leave assetIndex 0
        assetIndex = getHeightAssetCreated.getColumnInt(0);
        return getHeightAssetCreated.getColumnInt(1);
    }
    return backupHeight;
}

/**
 * Gets an asset by its assetIndex
 * @param assetIndex
 * @param amount - optional number of assets to include in object
 * @return
 */
DigiAsset Database::getAsset(uint64_t assetIndex, uint64_t amount) {
    //get data in assets table
    LockedStatement getAsset{_stmtGetAsset};
    getAsset.bindInt64(1, assetIndex);
    int rc = getAsset.executeStep();
    if (rc != SQLITE_ROW) {
        handleSpecialErrors();
        throw exceptionFailedSelect();
    }
    string assetId = getAsset.getColumnText(0);
    string cid = getAsset.getColumnText(1);
    string issuerAddress = getAsset.getColumnText(2);
    vector<uint8_t> serializedRules = getAsset.getColumnBlob(3).vector();
    unsigned int heightCreated = getAsset.getColumnInt(4);
    unsigned int heightUpdated = getAsset.getColumnInt(5);

    //lookup kyc and rules
    KYC issuer = getAddressKYC(issuerAddress);
    DigiAssetRules rules;
    size_t i = 0;
    deserialize(serializedRules, i, rules);

    //create and return object
    return {assetIndex, assetId, cid, issuer, rules, heightCreated, heightUpdated, amount};
}

/**
 * Resolves an assetId to its unique assetIndex.
 * Most assets have exactly one index and only assetId is needed. For assets
 * that have been reissued under multiple indexes, txid/vout must be supplied so
 * the specific variant living on that UTXO can be disambiguated.
 * @param assetId
 * @param txid - required only when the assetId maps to more than one index
 * @param vout
 * @return the matching assetIndex
 * Possible Errors:
 *  exceptionFailedSelect (unknown asset, or ambiguous with no/no-matching UTXO)
 */
uint64_t Database::getAssetIndex(const string& assetId, const string& txid, unsigned int vout) {
    //see if the asset exists and if only 1 index
    uint64_t assetIndex;
    { //shorten life of database lock
        LockedStatement getAssetIndex{_stmtGetAssetIndex};
        getAssetIndex.bindText(1, assetId);
        int rc = getAssetIndex.executeStep();
        if (rc != SQLITE_ROW) {
            throw exceptionFailedSelect();
        }
        assetIndex = getAssetIndex.getColumnInt(0);


        //check if more than 1
        rc = getAssetIndex.executeStep();
        if (rc != SQLITE_ROW) return assetIndex; //there was only 1
    }

    //more than 1 so see if the txid and vout provided match a utxo
    if (txid.empty()) throw exceptionFailedSelect();
    vector<uint64_t> assetIndexPossibilities;
    { //shorten life of database lock
        LockedStatement getAssetIndexOnUTXO{_stmtGetAssetIndexOnUTXO};
        Blob txidBlob(txid);
        getAssetIndexOnUTXO.bindBlob(1, txidBlob);
        getAssetIndexOnUTXO.bindInt(2, vout);
        while (getAssetIndexOnUTXO.executeStep() == SQLITE_ROW) {
            assetIndexPossibilities.push_back(getAssetIndexOnUTXO.getColumnInt(0));
        }
    }

    //filter possibilities for those that are the same assetId
    for (uint64_t assetIndexTest: assetIndexPossibilities) {
        DigiAsset asset = getAsset(assetIndexTest);
        if (asset.getAssetId() == assetId) return assetIndexTest;
    }
    throw exceptionFailedSelect();
}

/**
 * Returns every assetIndex sharing the given assetId (more than one only for
 * reissued assets), in ascending order. Empty if the asset is unknown.
 * @param assetId
 * @return
 */
vector<uint64_t> Database::getAssetIndexes(const std::string& assetId) {
    vector<uint64_t> assetIndexes;

    // Reset the prepared statement to its initial state and bind the assetId parameter
    LockedStatement getAssetIndex{_stmtGetAssetIndex};
    getAssetIndex.bindText(1, assetId);

    // Execute the query and collect all matching asset indexes
    while (getAssetIndex.executeStep() == SQLITE_ROW) {
        uint64_t assetIndex = getAssetIndex.getColumnInt64(0);
        assetIndexes.push_back(assetIndex);
    }

    return assetIndexes;
}

/**
 * Returns a list of {assetIndex, assetId, cid, height} ordered by the issuance height
 * @return
 */
std::vector<AssetBasics> Database::getAssetsIssued(unsigned int amount, unsigned int offset) {
    std::vector<AssetBasics> results;
    LockedStatement getAssetIDsOrderedByHeight{_stmtGetAssetIDsOrderedByHeight};
    getAssetIDsOrderedByHeight.bindInt(1, amount);
    getAssetIDsOrderedByHeight.bindInt(2, offset);
    while (getAssetIDsOrderedByHeight.executeStep() == SQLITE_ROW) {
        AssetBasics asset;
        asset.assetIndex = getAssetIDsOrderedByHeight.getColumnInt(0);
        asset.assetId = getAssetIDsOrderedByHeight.getColumnText(1);
        asset.cid = getAssetIDsOrderedByHeight.getColumnText(2);
        asset.height = getAssetIDsOrderedByHeight.getColumnInt(3);
        results.push_back(asset);
    }
    return results;
}

/**
 * Returns a list of {assetIndex, assetId, cid, height} ordered by the issuance height
 * @return
 */
std::vector<AssetBasics> Database::getLastAssetsIssued(unsigned int amount, unsigned int firstAsset) {
    std::vector<AssetBasics> results;
    LockedStatement getAssetIDsOrderedByHeight{_stmtGetLastAssetIssued};
    getAssetIDsOrderedByHeight.bindInt64(1, firstAsset);
    getAssetIDsOrderedByHeight.bindInt(2, amount);
    while (getAssetIDsOrderedByHeight.executeStep() == SQLITE_ROW) {
        AssetBasics asset;
        asset.assetIndex = getAssetIDsOrderedByHeight.getColumnInt(0);
        asset.assetId = getAssetIDsOrderedByHeight.getColumnText(1);
        asset.cid = getAssetIDsOrderedByHeight.getColumnText(2);
        asset.height = getAssetIDsOrderedByHeight.getColumnInt(3);
        results.push_back(asset);
    }
    return results;
}

/*
███████╗██╗      █████╗  ██████╗     ████████╗ █████╗ ██████╗ ██╗     ███████╗
██╔════╝██║     ██╔══██╗██╔════╝     ╚══██╔══╝██╔══██╗██╔══██╗██║     ██╔════╝
█████╗  ██║     ███████║██║  ███╗       ██║   ███████║██████╔╝██║     █████╗
██╔══╝  ██║     ██╔══██║██║   ██║       ██║   ██╔══██║██╔══██╗██║     ██╔══╝
██║     ███████╗██║  ██║╚██████╔╝       ██║   ██║  ██║██████╔╝███████╗███████╗
╚═╝     ╚══════╝╚═╝  ╚═╝ ╚═════╝        ╚═╝   ╚═╝  ╚═╝╚═════╝ ╚══════╝╚══════╝
 */
/**
 * Gets the value of a flag from the database
 * Possible Errors:
 *  exceptionFailedSelect
 */
int Database::getFlagInt(const string& flag, int defaultValue=INT_MIN) {
    //try to get from ram (leaf lock, released before any DB call) (B-DB4)
    {
        std::lock_guard<std::mutex> lk(_flagStateMutex);
        auto it = _flagState.find(flag);
        if (it != _flagState.end()) return it->second;
    }

    //get from database
    LockedStatement checkFlag{_stmtCheckFlag};
    checkFlag.bindText(1, flag);
    int rc = checkFlag.executeStep();
    if (rc != SQLITE_ROW) { //there should always be one
        if (defaultValue!=INT_MIN) return defaultValue;
        handleSpecialErrors(__LINE__);
        throw exceptionFailedSelect(); //failed to check database
    }

    //store in ram and return
    int val = checkFlag.getColumnInt(0);
    {
        std::lock_guard<std::mutex> lk(_flagStateMutex);
        _flagState[flag] = val;
    }
    return val;
}

/**
 * Gets the value of wasPrunedExchangeHistory flag from the database
 * Possible Errors:
 *  exceptionFailedSelect
 */
int Database::getBeenPrunedExchangeHistory() {
    return getFlagInt("wasPrunedExchangeHistory");
}

/**
 * Phase 03.1: true once the database is bound to the full-history verification profile
 */
bool Database::getFullHistoryBound() {
    return getFlagInt("dsassetFullHistory", 0) == 1;
}

/**
 * Phase 03.1: binds the database to the full-history verification profile (never unset here)
 */
void Database::setFullHistoryBound() {
    setFlagInt("dsassetFullHistory", 1);
}

/**
 * Gets the value of wasPrunedUTXOHistory flag from the database
 * Possible Errors:
 *  exceptionFailedSelect
 */
int Database::getBeenPrunedUTXOHistory() {
    return getFlagInt("wasPrunedUTXOHistory");
}

/**
 * Gets the value of wasPrunedVoteHistory flag from the database
 * Possible Errors:
 *  exceptionFailedSelect
 */
int Database::getBeenPrunedVoteHistory() {
    return getFlagInt("wasPrunedVoteHistory");
}


bool Database::getBeenPrunedNonAssetUTXOHistory() {
    return getFlagInt("wasPrunedNonAssetUTXOHistory");
}

/**
 * Sets the value of a flag in the database
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::setFlagInt(const std::string& flag, int state) {
    //INT_MIN + 1 stands for "not set yet": without a default a missing flag logs a database error
    //("no more rows available") although saving a new flag is normal
    if (getFlagInt(flag, INT_MIN + 1) == state) return; //no need to do anything

    //store in database
    LockedStatement setFlag{_stmtSetFlag};
    setFlag.bindText(1, flag);
    setFlag.bindInt(2, state);
    int rc = setFlag.executeStep();
    if (rc != SQLITE_DONE) { //there should always be one
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate(); //failed to check database
    }

    //store in ram (B-DB4)
    {
        std::lock_guard<std::mutex> lk(_flagStateMutex);
        _flagState[flag] = state;
    }
}

/**
 * Sets the value of wasPrunedExchangeHistory flag in the database
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::setBeenPrunedExchangeHistory(int state) {
    setFlagInt("wasPrunedExchangeHistory", state);
}

/**
 * Sets the value of wasPrunedUTXOHistory flag in the database
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::setBeenPrunedUTXOHistory(int state) {
    setFlagInt("wasPrunedUTXOHistory", state);
}

/**
 * Sets the value of wasPrunedVoteHistory flag in the database
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::setBeenPrunedVoteHistory(int state) {
    setFlagInt("wasPrunedVoteHistory", state);
}

void Database::setBeenPrunedNonAssetUTXOHistory(bool state) {
    setFlagInt("wasPrunedNonAssetUTXOHistory", state);
}


DigiByteCore::WalletVersion Database::getCompatibleWalletVersion() {
    return DigiByteCore::WalletVersion::unknown;

    //check if defined
    int allowedCoreVersion=getFlagInt("coreVersion",0);
    if (allowedCoreVersion>DigiByteCore::WalletVersion::unknown)
        return static_cast<DigiByteCore::WalletVersion>(allowedCoreVersion);

    //search database for v8 only values
    sqlite3_stmt* stmt;
    const char* sql8="SELECT * FROM utxos WHERE lower(substr(address, 1, 1)) IN ('0','1','2','3','4','5','6','7','8','9','a','b','c','e','f') LIMIT 1;";
    int rc = sqlite3_prepare_v2(_db, sql8, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) throw exceptionCreatingStatement();
    if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        setFlagInt("coreVersion",8);
        return DigiByteCore::WalletVersion::v8;
    }

    //search database for first tx that can show v7
    const char* sql7a="SELECT address FROM utxos WHERE txid='dd8a4a3b8ecdc14e4142ffb73a5b0c8801030f98dbd818f1b90ac3683b4f2c60' AND vout=0 LIMIT 1;";
    rc = sqlite3_prepare_v2(_db, sql7a, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) throw exceptionCreatingStatement();
    if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        //if 8 value will be 038776097791c01e02d4f729485361ba00e5fe7528bca55e416bbce611f0e9f10c which would trigger v8 code above so must be v7
        setFlagInt("coreVersion",7);
        return DigiByteCore::WalletVersion::v7;
    }

    //if pruning is turned on database could still be v7 otherwise database is compatible with both(unknown)
    const char* sql7b="SELECT address FROM utxos WHERE txid='344dd72b318f8676f420bd6c4a15cf4ca8cda5fa11efb14e0f109ab1acec5f25' AND vout=2 LIMIT 1;";
    rc = sqlite3_prepare_v2(_db, sql7b, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) throw exceptionCreatingStatement();
    if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        //if 8 value will be hex which would trigger v8 code above so must be v7
        setFlagInt("coreVersion",7);
        return DigiByteCore::WalletVersion::v7;
    }

    return DigiByteCore::WalletVersion::unknown;
}


/*
██████╗ ██╗      ██████╗  ██████╗██╗  ██╗    ████████╗ █████╗ ██████╗ ██╗     ███████╗
██╔══██╗██║     ██╔═══██╗██╔════╝██║ ██╔╝    ╚══██╔══╝██╔══██╗██╔══██╗██║     ██╔════╝
██████╔╝██║     ██║   ██║██║     █████╔╝        ██║   ███████║██████╔╝██║     █████╗
██╔══██╗██║     ██║   ██║██║     ██╔═██╗        ██║   ██╔══██║██╔══██╗██║     ██╔══╝
██████╔╝███████╗╚██████╔╝╚██████╗██║  ██╗       ██║   ██║  ██║██████╔╝███████╗███████╗
╚═════╝ ╚══════╝ ╚═════╝  ╚═════╝╚═╝  ╚═╝       ╚═╝   ╚═╝  ╚═╝╚═════╝ ╚══════╝╚══════╝
 */

/**
 * Sets the block hash
 * Possible Errors:
 *  exceptionFailedInsert
 * @param height
 * @param hash
 */
void Database::insertBlock(uint height, const std::string& hash, unsigned int time, unsigned char algo, double difficulty) {
    LockedStatement insertBlock{_stmtInsertBlock};
    insertBlock.bindInt(1, height);
    Blob hashBlob = Blob(hash);
    insertBlock.bindBlob(2, hashBlob);
    insertBlock.bindInt(3, time);
    insertBlock.bindInt(4, algo);
    insertBlock.bindDouble(5, difficulty);
    int rc = insertBlock.executeStep();
    if (rc != SQLITE_DONE) { //there should always be one
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr); //failed to check database
    }
}

/**
 * Gets the block hash
 * Possible Errors:
 *  exceptionDataPruned
 * @param height
 * @param hash
 */
std::string Database::getBlockHash(uint height) {
    LockedStatement getBlockHash{_stmtGetBlockHash};
    getBlockHash.bindInt(1, height);
    int rc = getBlockHash.executeStep();
    if (rc != SQLITE_ROW) {
        throw exceptionDataPruned();
    }
    Blob hash = getBlockHash.getColumnBlob(0);
    return hash.toHex();
}

/**
 * Gets the newest block height in database
 * Possible Errors:
 *  exceptionFailedSelect
 */
uint Database::getBlockHeight() {
    LockedStatement getBlockHeight{_stmtGetBlockHeight};
    int rc = getBlockHeight.executeStep();
    if (rc != SQLITE_ROW) { //there should always be one
        throw exceptionFailedSelect();
    }
    return getBlockHeight.getColumnInt(0);
}

/**
 * True if the chain analyzer has finished processing a specific height.
 *
 * getBlockHeight() returns the newest block in the database, which is the block that is about to be
 * processed(the sync phase stores a block before processing it), so everything below it is done.
 *
 * This is what lets callers tell "there are no assets on this output" apart from "we don't know".
 * An unspent output that carries assets always has a utxos row once its height has been processed
 * because pruning only ever deletes rows of outputs that have been spent(see pruneUTXO), so for an
 * indexed height a missing row is an answer rather than a gap.  Only valid for outputs known to be
 * unspent - a spent output's row may well have been pruned.
 *
 * @param height - height the output was created at.  0 if the caller does not know
 */
bool Database::isHeightIndexed(unsigned int height) {
    if (height == 0) return false; //caller does not know when it was created so we can't say
    try {
        return (height < getBlockHeight());
    } catch (const exceptionFailedSelect& e) {
        return false; //no blocks stored yet so nothing is indexed
    }
}

/**
 * Clears all blocks above a specific height.
 * Used when rolling back data
 * @return true if cleared; false if a statement failed and everything was rolled back
 */
bool Database::clearBlocksAboveHeight(uint height) {
    int rc;
    char* zErrMsg = nullptr;
    string lineEnd = to_string(height) + ";";
    string sqlCommands[] = {
            "DELETE FROM assets WHERE heightCreated>1 AND heightCreated>=" + lineEnd,
            "DELETE FROM exchange WHERE height>=" + lineEnd,
            "DELETE FROM kyc WHERE height>=" + lineEnd,
            "UPDATE kyc SET revoked=NULL WHERE revoked>=" + lineEnd,
            "DELETE FROM utxos WHERE heightCreated>=" + lineEnd,
            // Un-spend: clear BOTH heightDestroyed and spentTXID. Leaving spentTXID
            // set made getAssetTxHistory emit a dangling txid (NULL height) for a
            // UTXO the reorg un-spent. (B-DB3)
            "UPDATE utxos SET heightDestroyed=NULL, spentTXID=NULL WHERE heightDestroyed>=" + lineEnd,
            "DELETE FROM votes WHERE height>=" + lineEnd,
            //DigiDollar - same create/destroy pattern as utxos.  Missing these would leave
            //phantom DigiDollar balances and vaults behind after every reorg.
            "DELETE FROM ddutxos WHERE heightCreated>=" + lineEnd,
            "UPDATE ddutxos SET heightDestroyed=NULL, spentTXID=NULL WHERE heightDestroyed>=" + lineEnd,
            "DELETE FROM ddvaults WHERE heightCreated>=" + lineEnd,
            "UPDATE ddvaults SET heightRedeemed=NULL, redeemedTXID=NULL WHERE heightRedeemed>=" + lineEnd,
            "DELETE FROM ddoracle WHERE height>=" + lineEnd,
            "DELETE FROM blocks WHERE height>" + lineEnd,
            "UPDATE sqlite_sequence SET seq = (SELECT MAX(assetIndex) FROM assets) WHERE name = 'assets';",
            //DSIP-0001: data at heights >= height is gone, so if the committed anchor was at or
            //above it, the committed position is now height-1 (or nothing) and the generation
            //changes.  A clear above the anchor (the startup repair of an uncommitted header)
            //leaves the anchor and generation alone.
            "UPDATE dsanchor SET generation=generation+1, rewinds=rewinds+1, "
            "hash=(SELECT hash FROM blocks WHERE height=" + to_string(height) + "-1), "
            "height=CASE WHEN (SELECT hash FROM blocks WHERE height=" + to_string(height) + "-1) IS NULL THEN NULL ELSE " + to_string(height) + "-1 END "
            "WHERE id=1 AND height IS NOT NULL AND height>=" + lineEnd};
    // Atomic (all-or-nothing) so a mid-sequence failure can't leave utxos/assets/
    // votes/blocks mutually inconsistent (B-DB2). Non-throwing on purpose - this is
    // also called from startupFunction, which isn't inside the analyzer's recovery
    // try; on failure it rolls back and logs, and the analyzer re-reads state and
    // retries. Only manages a transaction if none is already open.
    bool ownTx = (_transactionDepth == 0);
    if (ownTx) txGateEnter(); //keep other threads' writes out of it, as startTransaction does
    if (ownTx) sqlite3_exec(_db, "BEGIN", nullptr, nullptr, nullptr);
    bool failed = false;
    for (const string& sql: sqlCommands) {
        rc = sqlite3_exec(_db, sql.c_str(), nullptr, nullptr, &zErrMsg);
        if (rc != SQLITE_OK) {
            std::string err = zErrMsg ? zErrMsg : "unknown";
            Log::GetInstance()->addMessage("clearBlocksAboveHeight failed (rolled back): " + err + " SQL: " + sql, Log::CRITICAL);
            sqlite3_free(zErrMsg);
            zErrMsg = nullptr;
            failed = true;
            break;
        }
    }
    if (ownTx) sqlite3_exec(_db, failed ? "ROLLBACK" : "COMMIT", nullptr, nullptr, nullptr);
    if (ownTx) txGateLeave();
    return !failed;
}

/*
 * DSIP-0001 support (DigiScript asset API).  See Database.h.
 */
void Database::dsEnsureTables() {
    const char* sql =
            "CREATE TABLE IF NOT EXISTS \"dsanchor\" (\"id\" INTEGER PRIMARY KEY CHECK(\"id\"=1), \"height\" INTEGER, \"hash\" BLOB, \"generation\" INTEGER NOT NULL, \"rewinds\" INTEGER NOT NULL);"
            "INSERT OR IGNORE INTO \"dsanchor\" VALUES (1,NULL,NULL,0,0);"
            "CREATE TABLE IF NOT EXISTS \"dsidentity\" (\"key\" TEXT PRIMARY KEY NOT NULL, \"value\" TEXT NOT NULL);";
    char* zErrMsg = nullptr;
    int rc = sqlite3_exec(_db, sql, nullptr, nullptr, &zErrMsg);
    if (rc != SQLITE_OK) {
        std::string err = zErrMsg ? zErrMsg : sqlite3_errmsg(_db);
        sqlite3_free(zErrMsg);
        throw exceptionFailedToCreateTable("dsanchor/dsidentity creation failed: " + err);
    }
}

void Database::dsSetCommittedAnchor(unsigned int height, const std::string& hash) {
    if (_transactionDepth == 0) throw std::logic_error("dsSetCommittedAnchor must run inside the block's transaction");
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, "UPDATE dsanchor SET height=?, hash=? WHERE id=1;", -1, &stmt, nullptr) != SQLITE_OK) {
        throw exceptionFailedUpdate();
    }
    Blob hashBlob(hash);
    sqlite3_bind_int64(stmt, 1, height);
    sqlite3_bind_blob(stmt, 2, hashBlob.data(), static_cast<int>(hashBlob.length()), SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) throw exceptionFailedUpdate();
}

bool Database::dsGetCommittedAnchor(unsigned int& height, std::string& hash) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, "SELECT height, hash FROM dsanchor WHERE id=1;", -1, &stmt, nullptr) != SQLITE_OK) {
        throw exceptionFailedSelect();
    }
    bool committed = false;
    if ((sqlite3_step(stmt) == SQLITE_ROW) && (sqlite3_column_type(stmt, 0) != SQLITE_NULL) &&
        (sqlite3_column_type(stmt, 1) != SQLITE_NULL)) {
        height = static_cast<unsigned int>(sqlite3_column_int64(stmt, 0));
        Blob b(sqlite3_column_blob(stmt, 1), sqlite3_column_bytes(stmt, 1));
        hash = b.toHex();
        committed = true;
    }
    sqlite3_finalize(stmt);
    return committed;
}

std::string Database::dsBindIdentity(const std::string& profile, const std::string& genesis,
                                    const std::string& decoderSemantics, const std::string& decoderCommit) {
    for (char c: profile + genesis) {
        if (!isalnum(static_cast<unsigned char>(c))) return "refusing to bind an identity with unexpected characters";
    }
    std::map<std::string, std::string> stored;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, "SELECT key, value FROM dsidentity;", -1, &stmt, nullptr) != SQLITE_OK) {
        return "dsidentity table unreadable";
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        stored[reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0))] =
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
    }
    sqlite3_finalize(stmt);

    //every value is bound, never concatenated into SQL
    auto put = [this](const std::string& key, const std::string& value) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(_db, "INSERT OR REPLACE INTO dsidentity VALUES (?,?);", -1, &st, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, value.c_str(), -1, SQLITE_TRANSIENT);
        bool ok = (sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        return ok;
    };
    auto newInstance = [this]() {
        std::string id;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(_db, "SELECT lower(hex(randomblob(16)));", -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            id = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        return id;
    };
    std::map<std::string, std::string> write;
    if (stored.empty()) {
        //first binding: record what the database already holds so a database indexed before it
        //was bound (by an older binary or another chain) is never presented as covered
        write["profile"] = profile;
        write["genesis"] = genesis;
        write["boundAtHeight"] = std::to_string(getBlockHeight());
        write["schema"] = "dsip0001-2";
        write["instance"] = newInstance();
        write["decoderSemantics"] = decoderSemantics;
        write["indexedDecoderCommits"] = decoderCommit;
    } else {
        if ((stored["genesis"] != genesis) || (stored["profile"] != profile)) {
            return "chain.db is bound to profile " + stored["profile"] + " genesis " + stored["genesis"] +
                   " but DigiByte Core reports profile " + profile + " genesis " + genesis;
        }
        if (stored["schema"] == "dsip0001-1") {
            //Phase 02.1 (REV-08): a Phase 02 database never recorded which decoder indexed it.
            //Give it an identity, but with unknown decoder semantics, so the API refuses it
            //(DECODER_MISMATCH) until it is rebuilt.  Nothing indexed is touched.
            write["schema"] = "dsip0001-2";
            write["instance"] = newInstance();
            write["decoderSemantics"] = "unknown (indexed under schema dsip0001-1)";
            write["indexedDecoderCommits"] = "unknown";
        } else if (stored["schema"] != "dsip0001-2") {
            return "chain.db identity schema " + stored["schema"] + " is not understood by this binary";
        } else {
            //record every binary that indexes into this database; a new one changes the anchor
            std::string commits = stored["indexedDecoderCommits"];
            std::string tail = commits.substr(commits.rfind(',') == std::string::npos ? 0 : commits.rfind(',') + 1);
            if (tail != decoderCommit) write["indexedDecoderCommits"] = commits.empty() ? decoderCommit : commits + "," + decoderCommit;
        }
    }
    if (write.empty()) return "";
    sqlite3_exec(_db, "BEGIN;", nullptr, nullptr, nullptr);
    for (const auto& kv: write) {
        if (kv.second.empty() || !put(kv.first, kv.second)) {
            sqlite3_exec(_db, "ROLLBACK;", nullptr, nullptr, nullptr);
            return "could not bind dsidentity (" + kv.first + ")";
        }
    }
    if (sqlite3_exec(_db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_exec(_db, "ROLLBACK;", nullptr, nullptr, nullptr);
        return "could not bind dsidentity";
    }
    return "";
}

/**
 * Get last blocks
 */
std::vector<BlockBasics> Database::getLastBlocks(unsigned int limit, unsigned int start) {
    std::vector<BlockBasics> results;
    LockedStatement getLastBlocks{_stmtGetLastBlocks};
    getLastBlocks.bindInt64(1, start);
    getLastBlocks.bindInt(2, limit);
    while (getLastBlocks.executeStep() == SQLITE_ROW) {
        BlockBasics block;
        block.height = getLastBlocks.getColumnInt(0);
        block.hash = getLastBlocks.getColumnBlob(1).toHex();
        block.time = getLastBlocks.getColumnInt(2);
        block.algo = getLastBlocks.getColumnInt(3);
        results.push_back(block);
    }
    return results;
}


/*
██╗   ██╗████████╗██╗  ██╗ ██████╗ ███████╗    ████████╗ █████╗ ██████╗ ██╗     ███████╗
██║   ██║╚══██╔══╝╚██╗██╔╝██╔═══██╗██╔════╝    ╚══██╔══╝██╔══██╗██╔══██╗██║     ██╔════╝
██║   ██║   ██║    ╚███╔╝ ██║   ██║███████╗       ██║   ███████║██████╔╝██║     █████╗
██║   ██║   ██║    ██╔██╗ ██║   ██║╚════██║       ██║   ██╔══██║██╔══██╗██║     ██╔══╝
╚██████╔╝   ██║   ██╔╝ ██╗╚██████╔╝███████║       ██║   ██║  ██║██████╔╝███████╗███████╗
 ╚═════╝    ╚═╝   ╚═╝  ╚═╝ ╚═════╝ ╚══════╝       ╚═╝   ╚═╝  ╚═╝╚═════╝ ╚══════╝╚══════╝
 */

/**
 * Creates a utxo entry in the database
 * @param issuance- 0 nothing, 1 asset, 2 block
 * Possible Errors:
 *  exceptionFailedInsert
 */
void Database::createUTXO(const AssetUTXO& value, unsigned int heightCreated, bool assetIssuance) {
    if (value.address.empty()) return; //op return don't store
    if (value.assets.empty() && getBeenPrunedNonAssetUTXOHistory()) {
        // Cache address + value so getAssetUTXO can return it without an RPC call
        std::string key = value.txid + ":" + std::to_string(value.vout);
        {
            std::lock_guard<std::mutex> lk(_utxoCacheMutex);   // (B-DB4)
            _utxoCacheActive[key] = {value.address, value.digibyte};
            // Rotate generations when active cache gets too large
            if (_utxoCacheActive.size() > MAX_UTXO_CACHE) {
                _utxoCacheOld = std::move(_utxoCacheActive);
                _utxoCacheActive.clear();
                _utxoCacheActive.reserve(MAX_UTXO_CACHE / 2);
            }
        }
        return; //non asset utxo and we aren't storing those
    }
    int rc;

    //add the main utxo
    LockedStatement createUTXO{_stmtCreateUTXO};
    createUTXO.bindText(1, value.address);
    Blob blobTXID = Blob(value.txid);
    createUTXO.bindBlob(2, blobTXID);
    createUTXO.bindInt(3, value.vout);
    createUTXO.bindNull(4);
    createUTXO.bindInt(5, 1);
    createUTXO.bindInt64(6, value.digibyte);
    createUTXO.bindInt(7, heightCreated);
    createUTXO.bindInt(8, 0);
    rc = createUTXO.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }

    //add any assets (reuse blobTXID from above — same txid)
    for (size_t aout = 0; aout < value.assets.size(); aout++) {
        createUTXO.reset();
        createUTXO.bindText(1, value.address);
        createUTXO.bindBlob(2, blobTXID);
        createUTXO.bindInt(3, value.vout);
        createUTXO.bindInt(4, aout);
        createUTXO.bindInt64(5, value.assets[aout].getAssetIndex());
        createUTXO.bindInt64(6, value.assets[aout].getCount());
        createUTXO.bindInt(7, heightCreated);
        createUTXO.bindInt(8, assetIssuance);
        rc = createUTXO.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedInsert(__LINE__);
        }
    }
}

/**
 * Marks a utxo as spent
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::spendUTXO(const std::string& txid, unsigned int vout, unsigned int heightSpent, const string& spentTXID) {
    LockedStatement spendUTXO{_stmtSpendUTXO};
    Blob blobTXID = Blob(txid);
    Blob blobSpendingTXID = Blob(spentTXID);
    spendUTXO.bindInt(1, heightSpent);
    spendUTXO.bindBlob(2, blobSpendingTXID);
    spendUTXO.bindBlob(3, blobTXID);
    spendUTXO.bindInt(4, vout);
    int rc = spendUTXO.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Returns the height a utxo was created and destroyed
 * @param txid
 * @param vout
 * @return
 */
pair<unsigned int, unsigned int> Database::getUTXOHeight(const std::string& txid, unsigned int vout) {
    LockedStatement getHeight{_stmtGetUTXOHeight};
    Blob blobTXID = Blob(txid);
    getHeight.bindBlob(1, blobTXID);
    getHeight.bindInt(2, vout);
    int rc = getHeight.executeStep();
    if (rc != SQLITE_ROW) {
        handleSpecialErrors();
        throw exceptionFailedSelect();
    }
    return {
            getHeight.getColumnInt(0), getHeight.getColumnInt(1)};
}

/**
 * Returns the address that owns (and would spend) the given txid:vout output.
 * If the UTXO is not in the database and non-asset UTXO history has been pruned,
 * falls back to the DigiByte Core wallet via getRawTransaction (only when a
 * single address is on the output).
 * @param txid
 * @param vout
 * @return
 * Possible Errors:
 *  exceptionFailedSelect (not found and no wallet fallback available)
 */
std::string Database::getSendingAddress(const string& txid, unsigned int vout) {
    LockedStatement getSpendingAddress{_stmtGetSpendingAddress};
    Blob blobTXID = Blob(txid);
    getSpendingAddress.bindBlob(1, blobTXID);
    getSpendingAddress.bindInt(2, vout);
    int rc = getSpendingAddress.executeStep();
    if (rc != SQLITE_ROW) {
        //try checking wallet
        AppMain* main = AppMain::GetInstance();
        if ((main->isDigiByteCoreSet()) && (getBeenPrunedNonAssetUTXOHistory())) {
            getrawtransaction_t txData = main->getDigiByteCore()->getRawTransaction(txid);
            if (txData.vout[vout].scriptPubKey.addresses.size() == 1) {
                return txData.vout[vout].scriptPubKey.addresses[0];
            }
        }

        //could not be found
        throw exceptionFailedSelect();
    }
    return getSpendingAddress.getColumnText(0);
}

/**
 * Removes all spent UTXOs below(not including) height
 * @param height
 */
void Database::pruneUTXO(unsigned int height) {
    //prune UTXOs
    {
        LockedStatement pruneUTXOs{_stmtPruneUTXOs};
        pruneUTXOs.bindInt(1, height);
        int rc = pruneUTXOs.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedDelete();
        }
    }

    //mark blocks that can't be rolled back anymore
    {
        LockedStatement removeNonReachable{_stmtRemoveNonReachable};
        removeNonReachable.bindInt(1, height);
        int rc = removeNonReachable.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedUpdate();
        }
    }

    //set was pruned flag
    setBeenPrunedUTXOHistory(height);
}

/**
 * Returns a UTXO with any possible assets that may be on it
 * Warning if looking up old transactions(behind chain analyser) this may return saying no assets if pruning is on and
 * not storing non digiasset utxos.
 * @param txid
 * @param vout
 * @param height - optional used for better error handling
 * @return
 */
AssetUTXO Database::getAssetUTXO(const string& txid, unsigned int vout, unsigned int height) {
    //try to get data from database
    AssetUTXO result;
    {
        LockedStatement getAssetUTXO{_stmtGetAssetUTXO};
        Blob blobTXID = Blob(txid);
        getAssetUTXO.bindBlob(1, blobTXID);
        getAssetUTXO.bindInt(2, vout);
        result.txid = txid;
        result.vout = vout;
        bool exists = false;
        while (getAssetUTXO.executeStep() == SQLITE_ROW) {
            exists = true;
            unsigned int assetIndex = getAssetUTXO.getColumnInt(2);
            uint64_t amount = getAssetUTXO.getColumnInt64(3);
            if (assetIndex == 1) {
                result.address = getAssetUTXO.getColumnText(0);
                result.digibyte = amount;
            } else {
                result.assets.emplace_back(getAsset(assetIndex, amount));
            }
        }
        if (exists) return result;
    }

    // Check if this was a known non-asset UTXO that we skipped storing. Hold the
    // cache lock across both generations' find+erase so a concurrent createUTXO
    // rotate can't invalidate the iterator mid-read. (B-DB4)
    std::string cacheKey = txid + ":" + std::to_string(vout);
    {
        std::lock_guard<std::mutex> lk(_utxoCacheMutex);
        // Check active cache first, then old generation
        auto cacheIt = _utxoCacheActive.find(cacheKey);
        if (cacheIt != _utxoCacheActive.end()) {
            result.txid = txid;
            result.vout = vout;
            result.address = cacheIt->second.address;
            result.digibyte = cacheIt->second.digibyte;
            result.assets.clear();
            _utxoCacheActive.erase(cacheIt);
            return result;
        }
        cacheIt = _utxoCacheOld.find(cacheKey);
        if (cacheIt != _utxoCacheOld.end()) {
            result.txid = txid;
            result.vout = vout;
            result.address = cacheIt->second.address;
            result.digibyte = cacheIt->second.digibyte;
            result.assets.clear();
            _utxoCacheOld.erase(cacheIt);
            return result;
        }
    }

    //UTXO not in DB and not in cache — in pruning mode this means it's a non-asset UTXO
    //that was never stored. During sync we can return a minimal result (no assets) without
    //an expensive RPC call. The address is only needed for cache invalidation which is
    //skipped during bulk sync anyway.
    if (getBeenPrunedNonAssetUTXOHistory()) {
        result.txid = txid;
        result.vout = vout;
        result.address = "";
        result.digibyte = 0;
        result.assets.clear();
        return result;
    }

    //check if we can/should get from the wallet
    AppMain* main = AppMain::GetInstance();
    if (!main->isDigiByteCoreSet() || (static_cast<int>(height) < getBeenPrunedUTXOHistory())) throw exceptionDataPruned();

    //get tx data from wallet
    getrawtransaction_t txData = main->getDigiByteCore()->getRawTransaction(txid);
    // Bounds-check before indexing: a caller-supplied vout out of range, or an
    // output with no decoded address (OP_RETURN / non-standard), would otherwise
    // be an out-of-range read / crash reachable from RPC. (B-DB5)
    if (vout >= txData.vout.size() || txData.vout[vout].scriptPubKey.addresses.empty()) {
        throw exceptionDataPruned();
    }
    result.txid = txid;
    result.vout = vout;
    result.digibyte = txData.vout[vout].valueS;
    result.address = txData.vout[vout].scriptPubKey.addresses[0];
    result.assets.clear();
    return result;
}

/**
 * Returns a list of UTXOs for a specific address.
 * Warning will not return all utxos if not storing non asset utxos and the address is not part of wallet
 * @param address
 * @return
 */
std::vector<AssetUTXO> Database::getAddressUTXOs(const string& address, unsigned int minConfirms, unsigned int maxConfirms) {
    vector<AssetUTXO> results;
    AssetUTXO entry;
    entry.address = address;

    //find acceptable search heights
    DigiByteCore* dgb = AppMain::GetInstance()->getDigiByteCore();
    unsigned int currentHeight = dgb->getBlockCount();
    unsigned int minConfirmHeight = currentHeight - minConfirms + 1;
    unsigned int maxConfirmHeight = 0;
    if (maxConfirms < currentHeight) maxConfirmHeight = currentHeight - maxConfirms + 1;

    //get all utxos that include DigiAssets
    Blob lastTxid{"00"};
    {
        LockedStatement getValidUTXO{_stmtGetValidUTXO};
        getValidUTXO.bindText(1, address);
        getValidUTXO.bindInt(2, maxConfirmHeight); //max confirms height will be lower bound
        getValidUTXO.bindInt(3, minConfirmHeight);
        int lastVout = -1;
        while (getValidUTXO.executeStep() == SQLITE_ROW) {
            //get next row value
            Blob txid = getValidUTXO.getColumnBlob(0);
            int vout = getValidUTXO.getColumnInt(1);
            unsigned int assetIndex = getValidUTXO.getColumnInt(3);
            uint64_t amount = getValidUTXO.getColumnInt64(4);

            //check if new utxo
            if ((lastTxid != txid) || (lastVout != vout)) {
                //save last utxo to the results
                if (lastTxid.length() != 1) {
                    results.emplace_back(entry);
                }

                //reset entry to new utxo values
                lastVout = vout;
                entry.txid = txid.toHex();
                entry.vout = vout;
                entry.address = address;
                entry.digibyte = 0;
                entry.assets = {};
            }
            lastTxid = txid;

            //add current row data
            if (assetIndex == 1) {
                //set the DGB
                entry.digibyte = amount;
            } else {
                //sql statement will always return in order
                entry.assets.push_back(getAsset(assetIndex, amount));
            }
        }
    }

    //save last entry
    if (lastTxid.length() != 1) {
        results.emplace_back(entry);
    }

    //check if there are any non asset utxo missing from the database
    if (getBeenPrunedNonAssetUTXOHistory()) {
        //see if we can get the rest of the data from the wallet
        vector<unspenttxout_t> walletUtxoData;
        try {
            walletUtxoData = dgb->listUnspent(minConfirms, maxConfirms, {address});
        } catch (...) {
            //ignore errors
        }
        for (const auto& walletUtxo: walletUtxoData) {
            //search to see if already in results
            bool isDuplicate = false;
            for (const auto& resultUtxo: results) {
                if (resultUtxo.txid == walletUtxo.txid && resultUtxo.vout == walletUtxo.n) {
                    isDuplicate = true;
                    break;
                }
            }

            //if not in results add to results
            if (!isDuplicate) {
                AssetUTXO newUtxo;
                newUtxo.txid = walletUtxo.txid;
                newUtxo.vout = walletUtxo.n;
                newUtxo.address = walletUtxo.address;
                newUtxo.digibyte = static_cast<uint64_t>(walletUtxo.amount * 100000000); // Assuming amount needs to be in satoshis
                newUtxo.assets = {};                                                     // No assets for non-asset UTXOs
                results.emplace_back(newUtxo);
            }
        }
    }

    return results;
}

/**
 * Returns a list of asset holders for a specific assetIndex, sorted by address
 * @param assetIndex
 * @param limit - most holders to return, -1 for all
 * @param offset - holders to skip first (paging)
 * @return
 */
std::vector<AssetHolder> Database::getAssetHolders(uint64_t assetIndex, int64_t limit, int64_t offset) {
    LockedStatement getAssetHolders{_stmtGetAssetHolders};
    getAssetHolders.bindInt64(1, assetIndex);
    getAssetHolders.bindInt64(2, limit);
    getAssetHolders.bindInt64(3, offset);
    vector<AssetHolder> result;
    while (getAssetHolders.executeStep() == SQLITE_ROW) {
        string address = getAssetHolders.getColumnText(0);
        uint64_t count = getAssetHolders.getColumnInt64(1);
        AssetHolder holder;
        holder.address = address;
        holder.count = count;
        result.emplace_back(holder);
    }
    return result;
}

/**
 * Returns a list of asset holders for every variant(assetIndex) of an assetId, sorted by
 * address, with each address's holdings of all variants summed
 * @param assetId
 * @param limit - most holders to return, -1 for all
 * @param offset - holders to skip first (paging)
 * @return
 */
std::vector<AssetHolder> Database::getAssetHolders(string assetId, int64_t limit, int64_t offset) {
    //get list of asset Indexes
    vector<uint64_t> assetIndexes = getAssetIndexes(assetId);

    //handle simple cases
    if (assetIndexes.empty()) return {};
    if (assetIndexes.size() == 1) return getAssetHolders(assetIndexes[0], limit, offset);

    //Several variants: merge them in SQL, so the page is cut before anything reaches memory.
    //Merging every variant's full holder list here first made one call cost as much as the
    //asset's whole holder history.
    string sql = "SELECT address,SUM(amount) FROM utxos WHERE assetIndex IN (";
    for (size_t i = 0; i < assetIndexes.size(); i++) sql += (i == 0) ? "?" : ",?";
    sql += ") AND heightDestroyed IS NULL GROUP BY address ORDER BY address LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    int bindIndex = 1;
    for (uint64_t assetIndex: assetIndexes) sqlite3_bind_int64(stmt, bindIndex++, static_cast<sqlite3_int64>(assetIndex));
    sqlite3_bind_int64(stmt, bindIndex++, limit);
    sqlite3_bind_int64(stmt, bindIndex, offset);
    vector<AssetHolder> mergedHolders;
    int rc;
    while ((rc = executeSqliteStepWithRetry(stmt)) == SQLITE_ROW) {
        AssetHolder holder;
        const unsigned char* address = sqlite3_column_text(stmt, 0);
        holder.address = address ? reinterpret_cast<const char*>(address) : "";
        holder.count = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        mergedHolders.emplace_back(holder);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) throw exceptionFailedSelect();
    return mergedHolders;
}

/**
 * Returns the number of unique assets (distinct assetIds) on the chain.
 */
uint64_t Database::getAssetCountOnChain() {
    //Cached for 30s.  The assetId index is only built once sync finishes, so until
    //then this is a full scan of the assets table plus a temporary sort - and the
    //console dashboard, the web console and getnodestats each asked every few seconds
    std::lock_guard<std::mutex> lock(_assetCountMutex);
    auto now = std::chrono::steady_clock::now();
    if (_assetCountCached != 0 && now - _assetCountAt < std::chrono::seconds(30)) return _assetCountCached;

    sqlite3_stmt* stmt = nullptr;
    uint64_t count = 0;
    if (sqlite3_prepare_v2(_db, "SELECT COUNT(DISTINCT assetId) FROM assets", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    _assetCountCached = count;
    _assetCountAt = now;
    return count;
}

/**
 * Highest assetIndex assigned in the assets table. Distinct from
 * getAssetCountOnChain() -- that returns distinct assetIds (which
 * undercounts reissuances by N-1), this returns the top row number
 * which is what listlastassets/listassets pagination is keyed on.
 *
 * Paginating explorers should use THIS value as the total, not
 * assetCount, so reissued-asset rows aren't silently clipped off the
 * end of the newest-first listing.
 *
 * Uses COALESCE to return 0 on an empty table instead of SQL NULL.
 */
uint64_t Database::getMaxAssetIndex() {
    sqlite3_stmt* stmt = nullptr;
    uint64_t maxIndex = 0;
    if (sqlite3_prepare_v2(_db, "SELECT COALESCE(MAX(assetIndex), 0) FROM assets", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            maxIndex = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    return maxIndex;
}

/**
 * Returns the total number assets that exist of this specific type.
 * The difference between this and the other getTotalAssetCount function is that if the asset has sub types this will only give total of the sub type provided
 * @param assetIndex
 * @return
 */
uint64_t Database::getTotalAssetCount(uint64_t assetIndex) {
    LockedStatement getTotalAssetCounta{_stmtGetTotalAssetCounta};
    getTotalAssetCounta.bindInt64(1, assetIndex);
    if (getTotalAssetCounta.executeStep() != SQLITE_ROW) throw exceptionFailedSelect();
    return getTotalAssetCounta.getColumnInt64(0);
}

/**
 * Returns the total number assets that exist of this specific type.
 * The difference between this and the other getTotalAssetCount function is this if the asset has sub types this will provide the total of all sub types
 * @param assetIndex
 * @return
 */
uint64_t Database::getTotalAssetCount(const string& assetId) {
    LockedStatement getTotalAssetCountb{_stmtGetTotalAssetCountb};
    getTotalAssetCountb.bindText(1, assetId);
    if (getTotalAssetCountb.executeStep() != SQLITE_ROW) throw exceptionFailedSelect();
    return getTotalAssetCountb.getColumnInt64(0);
}

/**
 * Returns the original number assets that exist of this specific type.
 * The difference between this and the other getOriginalAssetCount function is that if the asset has sub types this will only give total of the sub type provided
 * @param assetIndex
 * @return
 */
uint64_t Database::getOriginalAssetCount(uint64_t assetIndex) {
    if (getBeenPrunedUTXOHistory() > 0) throw exceptionDataPruned();
    LockedStatement getOriginalAssetCounta{_stmtGetOriginalAssetCounta};
    getOriginalAssetCounta.bindInt64(1, assetIndex);
    if (getOriginalAssetCounta.executeStep() != SQLITE_ROW) throw exceptionFailedSelect();
    return getOriginalAssetCounta.getColumnInt64(0);
}

/**
 * Returns the original number assets that exist of this specific type.
 * The difference between this and the other getOriginalAssetCount function is this if the asset has sub types this will provide the total of all sub types
 * @param assetIndex
 * @return
 */
uint64_t Database::getOriginalAssetCount(const string& assetId) {
    if (getBeenPrunedUTXOHistory() > -1) throw exceptionDataPruned();
    LockedStatement getOriginalAssetCountb{_stmtGetOriginalAssetCountb};
    getOriginalAssetCountb.bindText(1, assetId);
    if (getOriginalAssetCountb.executeStep() != SQLITE_ROW) throw exceptionFailedSelect();
    return getOriginalAssetCountb.getColumnInt64(0);
}

/**
 * Returns the TXIDs where the asset was created.
 * @param assetId
 * @return
 */
std::vector<IssuanceBasics> Database::getAssetIssuanceTXIDs(const string& assetId) {
    vector<IssuanceBasics> results;
    LockedStatement getAssetIssuanceTXIDs{_stmtGetAssetIssuanceTXIDs};
    getAssetIssuanceTXIDs.bindText(1, assetId);
    while (getAssetIssuanceTXIDs.executeStep() == SQLITE_ROW) {
        IssuanceBasics issuance;
        issuance.assetIndex = getAssetIssuanceTXIDs.getColumnInt(0);
        issuance.txid = getAssetIssuanceTXIDs.getColumnBlob(1).toHex();
        issuance.amount = getAssetIssuanceTXIDs.getColumnInt64(2);
        issuance.height = getAssetIssuanceTXIDs.getColumnInt(3);
        issuance.cid = getAssetIssuanceTXIDs.getColumnText(4);
        results.push_back(issuance);
    }
    return results;
}
/**
 * Returns a list of TXIDs that involve this asset in order they happened
 * The difference between this and the other getAssetTxHistory function is that if the asset has sub types this will only give history for the sub type provide
 * @param assetIndex
 * @return
 */
std::vector<std::string> Database::getAssetTxHistory(uint64_t assetIndex) {
    if (getBeenPrunedUTXOHistory() > -1) throw exceptionDataPruned();
    vector<string> results;
    LockedStatement getAssetTxHistorya{_stmtGetAssetTxHistorya};
    getAssetTxHistorya.bindInt64(1, assetIndex);
    getAssetTxHistorya.bindInt64(2, assetIndex);
    getAssetTxHistorya.bindInt64(3, assetIndex);
    while (getAssetTxHistorya.executeStep() == SQLITE_ROW) {
        Blob txid = getAssetTxHistorya.getColumnBlob(0);
        results.push_back(txid.toHex());
    }
    return results;
}

/**
 * Returns a list of TXIDs that involve this asset in order they happened
 * The difference between this and the other getAssetTxHistory function is this if the asset has sub types this will provide the history of all sub types
 * @param assetIndex
 * @return
 */
std::vector<std::string> Database::getAssetTxHistory(const string& assetId) {
    if (getBeenPrunedUTXOHistory() > -1) throw exceptionDataPruned();
    vector<string> results;
    LockedStatement getAssetTxHistoryb{_stmtGetAssetTxHistoryb};
    getAssetTxHistoryb.bindText(1, assetId);
    getAssetTxHistoryb.bindText(2, assetId);
    getAssetTxHistoryb.bindText(3, assetId);
    while (getAssetTxHistoryb.executeStep() == SQLITE_ROW) {
        Blob txid = getAssetTxHistoryb.getColumnBlob(0);
        results.push_back(txid.toHex());
    }
    return results;
}

/**
 * Returns list of TXIDs that involve an address
 * @param address
 * @param minHeight - optional minimum height to return
 * @param maxHeight - optional maximum height to return
 * @return
 */
std::vector<std::string> Database::getAddressTxList(const string& address, unsigned int minHeight, unsigned int maxHeight, unsigned int limit) {
    if (getBeenPrunedUTXOHistory() > 0) throw exceptionDataPruned();
    vector<string> results;
    LockedStatement getAddressTxHistory{_stmtGetAddressTxHistory};
    getAddressTxHistory.bindText(1, address);
    getAddressTxHistory.bindInt64(2, minHeight);
    getAddressTxHistory.bindInt64(3, maxHeight);
    getAddressTxHistory.bindInt64(4, limit * 2);
    getAddressTxHistory.bindText(5, address);
    getAddressTxHistory.bindInt64(6, minHeight);
    getAddressTxHistory.bindInt64(7, maxHeight);
    getAddressTxHistory.bindInt64(8, limit * 2);
    //same four bindings again for the two ddutxos arms
    getAddressTxHistory.bindText(9, address);
    getAddressTxHistory.bindInt64(10, minHeight);
    getAddressTxHistory.bindInt64(11, maxHeight);
    getAddressTxHistory.bindInt64(12, limit * 2);
    getAddressTxHistory.bindText(13, address);
    getAddressTxHistory.bindInt64(14, minHeight);
    getAddressTxHistory.bindInt64(15, maxHeight);
    getAddressTxHistory.bindInt64(16, limit * 2);
    getAddressTxHistory.bindInt64(17, limit);
    while (getAddressTxHistory.executeStep() == SQLITE_ROW) {
        Blob txid = getAddressTxHistory.getColumnBlob(0);
        results.push_back(txid.toHex());
    }
    return results;
}

/**
 * Returns a list of assets created by the specified address
 * @param address
 * @return
 */
std::vector<uint64_t> Database::getAssetsCreatedByAddress(const string& address) {
    if (getBeenPrunedUTXOHistory() > -1) throw exceptionDataPruned();
    vector<uint64_t> results;
    LockedStatement getAssetCreateByAddress{_stmtGetAssetCreateByAddress};
    getAssetCreateByAddress.bindText(1, address);
    while (getAssetCreateByAddress.executeStep() == SQLITE_ROW) {
        results.push_back(getAssetCreateByAddress.getColumnInt64(0));
    }
    return results;
}

/**
 * Returns assetIndex and count for assets in an address.   If non asset utxo are stored also returns DigiByte as index 1
 * @param address
 * @return
 */
std::vector<AssetCount> Database::getAddressHoldings(const string& address) {
    std::vector<AssetCount> results;

    LockedStatement getAddressHoldings{_stmtGetAddressHoldings};
    getAddressHoldings.bindText(1, address);
    while (getAddressHoldings.executeStep() == SQLITE_ROW) {
        AssetCount a;
        a.assetIndex = static_cast<unsigned int>(getAddressHoldings.getColumnInt(0));
        a.count = static_cast<uint64_t>(getAddressHoldings.getColumnInt64(1));
        results.emplace_back(a);
    }
    return results;
}

/*
███████╗██╗  ██╗ ██████╗██╗  ██╗ █████╗ ███╗   ██╗ ██████╗ ███████╗    ██╗    ██╗ █████╗ ████████╗ ██████╗██╗  ██╗
██╔════╝╚██╗██╔╝██╔════╝██║  ██║██╔══██╗████╗  ██║██╔════╝ ██╔════╝    ██║    ██║██╔══██╗╚══██╔══╝██╔════╝██║  ██║
█████╗   ╚███╔╝ ██║     ███████║███████║██╔██╗ ██║██║  ███╗█████╗      ██║ █╗ ██║███████║   ██║   ██║     ███████║
██╔══╝   ██╔██╗ ██║     ██╔══██║██╔══██║██║╚██╗██║██║   ██║██╔══╝      ██║███╗██║██╔══██║   ██║   ██║     ██╔══██║
███████╗██╔╝ ██╗╚██████╗██║  ██║██║  ██║██║ ╚████║╚██████╔╝███████╗    ╚███╔███╔╝██║  ██║   ██║   ╚██████╗██║  ██║
╚══════╝╚═╝  ╚═╝ ╚═════╝╚═╝  ╚═╝╚═╝  ╚═╝╚═╝  ╚═══╝ ╚═════╝ ╚══════╝     ╚══╝╚══╝ ╚═╝  ╚═╝   ╚═╝    ╚═════╝╚═╝  ╚═╝
 */

/**
 * Returns true if the address is on the exchange-rate watch list. Uses the
 * in-RAM buffer of watch addresses when it is populated; if the list grew too
 * large to buffer it falls back to querying the exchangeWatch table.
 * @param address
 * @return
 */
bool Database::isWatchAddress(const string& address) {
    //check the RAM buffer if it's in use (leaf lock, released before any DB call) (B-DB4)
    {
        std::lock_guard<std::mutex> lk(_exchangeWatchMutex);
        if (!_exchangeWatchAddresses.empty()) {
            for (const string& watchAddress: _exchangeWatchAddresses) {
                if (watchAddress == address) return true;
            }
            return false;
        }
    }

    //too many watch addresses to buffer (or none) -> query the database
    LockedStatement isWatchAddress{_stmtIsWatchAddress};
    isWatchAddress.bindText(1, address);
    int rc = isWatchAddress.executeStep();
    return (rc == SQLITE_ROW);
}

/**
 * Adds an address to the exchange-rate watch list (no-op if already present).
 * Keeps the RAM buffer in sync; if the buffer reaches the max watch size it is
 * cleared and subsequent lookups fall back to the database.
 * @param address
 * Possible Errors:
 *  exceptionFailedInsert
 */
void Database::addWatchAddress(const string& address) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    //make sure not already on watch list
    if (isWatchAddress(address)) return;

    //add to database
    LockedStatement addWatchAddress{_stmtAddWatchAddress};
    addWatchAddress.bindText(1, address);
    int rc = addWatchAddress.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }

    //add to watch buffer if using buffer (isWatchAddress above already released
    //the lock, so this is not nested) (B-DB4)
    std::lock_guard<std::mutex> lk(_exchangeWatchMutex);
    if (_exchangeWatchAddresses.empty()) return;
    if (_exchangeWatchAddresses.size() == DIGIBYTECORE_DATABASE_CHAIN_WATCH_MAX) {
        _exchangeWatchAddresses.clear(); //got to big won't use buffer anymore
        return;
    }
    _exchangeWatchAddresses.push_back(address);
}

/*
███████╗██╗  ██╗ ██████╗██╗  ██╗ █████╗ ███╗   ██╗ ██████╗ ███████╗    ██████╗  █████╗ ████████╗███████╗
██╔════╝╚██╗██╔╝██╔════╝██║  ██║██╔══██╗████╗  ██║██╔════╝ ██╔════╝    ██╔══██╗██╔══██╗╚══██╔══╝██╔════╝
█████╗   ╚███╔╝ ██║     ███████║███████║██╔██╗ ██║██║  ███╗█████╗      ██████╔╝███████║   ██║   █████╗
██╔══╝   ██╔██╗ ██║     ██╔══██║██╔══██║██║╚██╗██║██║   ██║██╔══╝      ██╔══██╗██╔══██║   ██║   ██╔══╝
███████╗██╔╝ ██╗╚██████╗██║  ██║██║  ██║██║ ╚████║╚██████╔╝███████╗    ██║  ██║██║  ██║   ██║   ███████╗
╚══════╝╚═╝  ╚═╝ ╚═════╝╚═╝  ╚═╝╚═╝  ╚═╝╚═╝  ╚═══╝ ╚═════╝ ╚══════╝    ╚═╝  ╚═╝╚═╝  ╚═╝   ╚═╝   ╚══════╝
 */

/**
 * Gets the excahnge rates at a specific height
 * @param height
 * @return
 */
vector<Database::exchangeRateHistoryValue> Database::getExchangeRatesAtHeight(unsigned int height) {
    vector<exchangeRateHistoryValue> firstEntry;
    LockedStatement exchangeRatesAyHeight{_stmtExchangeRatesAtHeight};
    exchangeRatesAyHeight.bindInt(1, height);
    while (exchangeRatesAyHeight.executeStep() == SQLITE_ROW) {
        exchangeRateHistoryValue val;
        val.height = (unsigned int) exchangeRatesAyHeight.getColumnInt(0);
        val.address = exchangeRatesAyHeight.getColumnText(1);
        val.index = (unsigned char) exchangeRatesAyHeight.getColumnInt(2);
        val.value = exchangeRatesAyHeight.getColumnDouble(3);
        firstEntry.push_back(val);
    }
    return firstEntry;
}

/**
 * This function should only ever be called by the chain analyzer
 */
void Database::addExchangeRate(const string& address, unsigned int index, unsigned int height, double exchangeRate) {
    int rc;
    {
        LockedStatement addExchangeRate{_stmtAddExchangeRate};
        addExchangeRate.bindText(1, address);
        addExchangeRate.bindInt(2, index);
        addExchangeRate.bindInt(3, height);
        addExchangeRate.bindDouble(4, exchangeRate);
        rc = addExchangeRate.executeStep();
    }

    //address/index/height already exists - a second EXCHANGE_PUBLISH tx in this same block
    //already set this rate.  Keep the value from whichever tx is later in the block instead
    //of crashing the node.
    if (rc == SQLITE_CONSTRAINT) {
        Log::GetInstance()->addMessage(
                "Duplicate exchange rate publish in same block, overwriting previous value: address=" + address +
                        " index=" + to_string(index) + " height=" + to_string(height) + " value=" + to_string(exchangeRate),
                Log::WARNING);
        LockedStatement replaceExchangeRate{_stmtReplaceExchangeRate};
        replaceExchangeRate.bindDouble(1, exchangeRate);
        replaceExchangeRate.bindText(2, address);
        replaceExchangeRate.bindInt(3, index);
        replaceExchangeRate.bindInt(4, height);
        rc = replaceExchangeRate.executeStep();
    }

    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Removes all exchange history below(not including) pruneHeight
 * also include the last tx before this height
 * @param pruneHeight
 */
void Database::pruneExchange(unsigned int pruneHeight) {
    //we need to keep at least 1 value before prune height for each value so let's find the newest before prune height for each exchange rate
    vector<exchangeRateHistoryValue> firstEntry = getExchangeRatesAtHeight(pruneHeight - 1);

    //delete from exchange where pruneHeight<pruneHeight;
    {
        LockedStatement pruneExchangeRate{_stmtPruneExchangeRate};
        pruneExchangeRate.bindInt(1, pruneHeight);
        int rc = pruneExchangeRate.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedDelete();
        }
    }

    //mark blocks that can't be rolled back anymore
    {
        LockedStatement removeNonReachable{_stmtRemoveNonReachable};
        removeNonReachable.bindInt(1, pruneHeight);
        int rc = removeNonReachable.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedUpdate();
        }
    }

    //add first values back in to table
    for (exchangeRateHistoryValue& kept: firstEntry) {
        addExchangeRate(kept.address, kept.index, kept.height, kept.value);
    }

    //set was pruned flag
    setBeenPrunedExchangeHistory(pruneHeight);
}

/**
 * Return min value that was live within the last 240 blocks(so we need to include value before that time since it was live at cut off)
 * @param rate
 * @param height
 * @return
 */
double Database::getAcceptedExchangeRate(const ExchangeRate& rate, unsigned int height) {
    //see if there is an exchange rate or not
    if (!rate.enabled()) return 100000000;

    //historic errors
    if ((height >= 16562773) && (height <= 16562782) && (rate.index == 1) &&
        (rate.address == "dgb1qunxh378eltj2jrwza5sj9grvu5xud43vqvudwh")) {
        return 9032962000;
    }

    //look up exchange rate
    LockedStatement getValidExchangeRate{_stmtGetValidExchangeRate};
    getValidExchangeRate.bindInt(1, height);
    getValidExchangeRate.bindText(2, rate.address);
    getValidExchangeRate.bindInt(3, rate.index);
    double min = numeric_limits<double>::infinity();
    while (getValidExchangeRate.executeStep() == SQLITE_ROW) {
        //check if smallest
        double currentRate = getValidExchangeRate.getColumnDouble(0);
        if (currentRate < min) min = currentRate;

        //check if that was the last sample(this test is done after the sample taken because we want to always get at least 1 sample past the expiry unless sample falls exactly on the expiry)
        unsigned int sampleHeight = getValidExchangeRate.getColumnInt(1);
        if (sampleHeight <= height - DigiAsset::EXCHANGE_RATE_LENIENCY) break;
    }
    if (min == numeric_limits<double>::infinity()) throw out_of_range("Unknown Exchange Rate");
    return min;
}

/**
 * Returns the most recent exchange rate value published by the given
 * rate source (address + index), regardless of height.
 * @param rate
 * @return
 * Possible Errors:
 *  std::out_of_range if no rate has ever been recorded for this source
 */
double Database::getCurrentExchangeRate(const ExchangeRate& rate) {
    LockedStatement getCurrentExchangeRate{_stmtGetCurrentExchangeRate};
    getCurrentExchangeRate.bindText(1, rate.address);
    getCurrentExchangeRate.bindInt(2, rate.index);
    if (getCurrentExchangeRate.executeStep() != SQLITE_ROW) throw out_of_range("Unknown Exchange Rate");
    return getCurrentExchangeRate.getColumnDouble(0);
}

/*
██████╗ ██╗ ██████╗ ██╗██████╗  ██████╗ ██╗     ██╗      █████╗ ██████╗
██╔══██╗██║██╔════╝ ██║██╔══██╗██╔═══██╗██║     ██║     ██╔══██╗██╔══██╗
██║  ██║██║██║  ███╗██║██║  ██║██║   ██║██║     ██║     ███████║██████╔╝
██║  ██║██║██║   ██║██║██║  ██║██║   ██║██║     ██║     ██╔══██║██╔══██╗
██████╔╝██║╚██████╔╝██║██████╔╝╚██████╔╝███████╗███████╗██║  ██║██║  ██║
╚═════╝ ╚═╝ ╚═════╝ ╚═╝╚═════╝  ╚═════╝ ╚══════╝╚══════╝╚═╝  ╚═╝╚═╝  ╚═╝
 */

void Database::createDigiDollarUTXO(const string& txid, uint16_t vout, const string& address,
                                    uint64_t amount, unsigned int heightCreated) {
    if (address.empty()) return; //nothing we could ever attribute a balance to
    if (amount == 0) return;     //a zero value DigiDollar output carries nothing

    LockedStatement createDDUTXO{_stmtCreateDDUTXO};
    Blob blobTXID = Blob(txid);
    createDDUTXO.bindBlob(1, blobTXID);
    createDDUTXO.bindInt(2, vout);
    createDDUTXO.bindText(3, address);
    createDDUTXO.bindInt64(4, static_cast<int64_t>(amount));
    createDDUTXO.bindInt(5, heightCreated);
    int rc = createDDUTXO.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert();
    }
}

uint64_t Database::spendDigiDollarUTXO(const string& txid, uint16_t vout, unsigned int height,
                                       const string& spentTXID) {
    //look the amount up first so callers can keep a running supply total without a second query
    uint64_t amount = getDigiDollarOnUTXO(txid, vout);
    if (amount == 0) return 0;

    LockedStatement spendDDUTXO{_stmtSpendDDUTXO};
    Blob blobSpender = Blob(spentTXID);
    Blob blobTXID = Blob(txid);
    spendDDUTXO.bindInt(1, height);
    spendDDUTXO.bindBlob(2, blobSpender);
    spendDDUTXO.bindBlob(3, blobTXID);
    spendDDUTXO.bindInt(4, vout);
    int rc = spendDDUTXO.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
    return amount;
}

uint64_t Database::getDigiDollarOnUTXO(const string& txid, uint16_t vout) {
    LockedStatement getDDUTXO{_stmtGetDDUTXO};
    Blob blobTXID = Blob(txid);
    getDDUTXO.bindBlob(1, blobTXID);
    getDDUTXO.bindInt(2, vout);
    if (getDDUTXO.executeStep() != SQLITE_ROW) return 0;
    return static_cast<uint64_t>(getDDUTXO.getColumnInt64(0));
}

bool Database::isDigiDollarUTXO(const string& txid, uint16_t vout) {
    return getDigiDollarOnUTXO(txid, vout) != 0;
}

uint64_t Database::getDigiDollarBalance(const string& address) {
    LockedStatement getDDBalance{_stmtGetDDBalance};
    getDDBalance.bindText(1, address);
    if (getDDBalance.executeStep() != SQLITE_ROW) return 0;
    return static_cast<uint64_t>(getDDBalance.getColumnInt64(0));
}

vector<DigiDollarUTXO> Database::getDigiDollarUTXOs(const string& address) {
    vector<DigiDollarUTXO> results;
    LockedStatement getDDUTXOs{_stmtGetDDUTXOs};
    getDDUTXOs.bindText(1, address);
    while (getDDUTXOs.executeStep() == SQLITE_ROW) {
        DigiDollarUTXO utxo;
        utxo.txid = getDDUTXOs.getColumnBlob(0).toHex();
        utxo.vout = static_cast<uint16_t>(getDDUTXOs.getColumnInt(1));
        utxo.address = address;
        utxo.amount = static_cast<uint64_t>(getDDUTXOs.getColumnInt64(2));
        utxo.heightCreated = getDDUTXOs.getColumnInt(3);
        results.push_back(utxo);
    }
    return results;
}

void Database::createDigiDollarVault(const string& txid, uint16_t vout, const string& address,
                                     uint64_t collateral, uint64_t minted, unsigned int lockHeight,
                                     uint8_t lockTier, unsigned int heightCreated) {
    LockedStatement createDDVault{_stmtCreateDDVault};
    Blob blobTXID = Blob(txid);
    createDDVault.bindBlob(1, blobTXID);
    createDDVault.bindInt(2, vout);
    createDDVault.bindText(3, address);
    createDDVault.bindInt64(4, static_cast<int64_t>(collateral));
    createDDVault.bindInt64(5, static_cast<int64_t>(minted));
    createDDVault.bindInt(6, lockHeight);
    createDDVault.bindInt(7, lockTier);
    createDDVault.bindInt(8, heightCreated);
    int rc = createDDVault.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert();
    }
}

uint64_t Database::redeemDigiDollarVault(const string& txid, uint16_t vout, unsigned int height,
                                         const string& redeemedTXID) {
    uint64_t minted;
    {
        LockedStatement getDDVault{_stmtGetDDVault};
        Blob blobTXID = Blob(txid);
        getDDVault.bindBlob(1, blobTXID);
        getDDVault.bindInt(2, vout);
        if (getDDVault.executeStep() != SQLITE_ROW) return 0; //not a vault we know about
        minted = static_cast<uint64_t>(getDDVault.getColumnInt64(0));
    }

    LockedStatement redeemDDVault{_stmtRedeemDDVault};
    Blob blobTXID = Blob(txid);
    Blob blobRedeemer = Blob(redeemedTXID);
    redeemDDVault.bindInt(1, height);
    redeemDDVault.bindBlob(2, blobRedeemer);
    redeemDDVault.bindBlob(3, blobTXID);
    redeemDDVault.bindInt(4, vout);
    int rc = redeemDDVault.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
    return minted;
}

vector<DigiDollarVault> Database::getDigiDollarVaults(const string& address, bool includeRedeemed) {
    vector<DigiDollarVault> results;
    LockedStatement getDDVaults{_stmtGetDDVaults};
    getDDVaults.bindText(1, address);
    getDDVaults.bindInt(2, includeRedeemed ? 1 : 0);
    while (getDDVaults.executeStep() == SQLITE_ROW) {
        DigiDollarVault vault;
        vault.txid = getDDVaults.getColumnBlob(0).toHex();
        vault.vout = static_cast<uint16_t>(getDDVaults.getColumnInt(1));
        vault.address = address;
        vault.collateral = static_cast<uint64_t>(getDDVaults.getColumnInt64(2));
        vault.minted = static_cast<uint64_t>(getDDVaults.getColumnInt64(3));
        vault.lockHeight = getDDVaults.getColumnInt(4);
        vault.lockTier = static_cast<uint8_t>(getDDVaults.getColumnInt(5));
        vault.heightCreated = getDDVaults.getColumnInt(6);
        vault.redeemed = (getDDVaults.getColumnInt(7) != 0); //query returns heightRedeemed IS NOT NULL
        results.push_back(vault);
    }
    return results;
}

void Database::addDigiDollarRate(unsigned int height, unsigned int epoch, uint64_t price,
                                 unsigned int time, unsigned int participants) {
    LockedStatement addDDRate{_stmtAddDDRate};
    addDDRate.bindInt(1, epoch);
    addDDRate.bindInt(2, height);
    addDDRate.bindInt64(3, static_cast<int64_t>(price));
    addDDRate.bindInt(4, time);
    addDDRate.bindInt(5, participants);
    int rc = addDDRate.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert();
    }
}

DigiDollarRate Database::getDigiDollarRateAtHeight(unsigned int height) {
    LockedStatement getDDRate{_stmtGetDDRateAtHeight};
    getDDRate.bindInt(1, height);
    if (getDDRate.executeStep() != SQLITE_ROW) throw out_of_range("No DigiDollar oracle price known");
    DigiDollarRate rate;
    rate.height = getDDRate.getColumnInt(0);
    rate.epoch = getDDRate.getColumnInt(1);
    rate.price = static_cast<uint64_t>(getDDRate.getColumnInt64(2));
    rate.time = getDDRate.getColumnInt(3);
    rate.participants = getDDRate.getColumnInt(4);
    return rate;
}

DigiDollarRate Database::getCurrentDigiDollarRate() {
    //Deliberately its own statement rather than getDigiDollarRateAtHeight(UINT_MAX): the bind
    //takes a signed int, so UINT_MAX arrives as -1 and "WHERE height<=-1" silently matches
    //nothing.  Asking for the newest row directly cannot be got wrong that way.
    LockedStatement getDDRateLatest{_stmtGetDDRateLatest};
    if (getDDRateLatest.executeStep() != SQLITE_ROW) throw out_of_range("No DigiDollar oracle price known");
    DigiDollarRate rate;
    rate.height = getDDRateLatest.getColumnInt(0);
    rate.epoch = getDDRateLatest.getColumnInt(1);
    rate.price = static_cast<uint64_t>(getDDRateLatest.getColumnInt64(2));
    rate.time = getDDRateLatest.getColumnInt(3);
    rate.participants = getDDRateLatest.getColumnInt(4);
    return rate;
}

vector<DigiDollarRate> Database::getDigiDollarRateHistory(unsigned int startHeight, unsigned int endHeight,
                                                          unsigned int limit) {
    vector<DigiDollarRate> results;
    LockedStatement getDDRateHistory{_stmtGetDDRateHistory};
    getDDRateHistory.bindInt(1, startHeight);
    getDDRateHistory.bindInt64(2, endHeight); //64 bit: an unsigned max sentinel binds as -1 otherwise
    getDDRateHistory.bindInt64(3, static_cast<int64_t>(limit));
    while (getDDRateHistory.executeStep() == SQLITE_ROW) {
        DigiDollarRate rate;
        rate.height = getDDRateHistory.getColumnInt(0);
        rate.epoch = getDDRateHistory.getColumnInt(1);
        rate.price = static_cast<uint64_t>(getDDRateHistory.getColumnInt64(2));
        rate.time = getDDRateHistory.getColumnInt(3);
        rate.participants = getDDRateHistory.getColumnInt(4);
        results.push_back(rate);
    }
    return results;
}

DigiDollarSummary Database::getDigiDollarSummary() {
    DigiDollarSummary summary;

    //one aggregate pass per table rather than per address - this is called by both the stats
    //system and getdigidollarinfo, so it runs often enough to be worth keeping cheap
    const char* supplySql = "SELECT COALESCE(SUM(amount),0), COUNT(DISTINCT address) FROM ddutxos WHERE heightDestroyed IS NULL;";
    const char* vaultSql = "SELECT COALESCE(SUM(collateral),0), COALESCE(SUM(minted),0), COUNT(*) FROM ddvaults WHERE heightRedeemed IS NULL;";
    const char* totalSql = "SELECT COALESCE(SUM(minted),0), COALESCE(SUM(CASE WHEN heightRedeemed IS NOT NULL THEN minted ELSE 0 END),0) FROM ddvaults;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, supplySql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
            summary.supply = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
            summary.holders = static_cast<unsigned int>(sqlite3_column_int(stmt, 1));
        }
    }
    sqlite3_finalize(stmt);

    if (sqlite3_prepare_v2(_db, vaultSql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
            summary.collateral = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
            summary.vaults = static_cast<unsigned int>(sqlite3_column_int(stmt, 2));
        }
    }
    sqlite3_finalize(stmt);

    if (sqlite3_prepare_v2(_db, totalSql, -1, &stmt, nullptr) == SQLITE_OK) {
        if (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
            summary.mintedTotal = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
            summary.redeemedTotal = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        }
    }
    sqlite3_finalize(stmt);

    try {
        summary.price = getCurrentDigiDollarRate().price;
    } catch (const out_of_range&) {
        summary.price = 0; //no oracle commitment recorded yet
    }
    return summary;
}

unsigned int Database::getDigiDollarLastEpoch() {
    LockedStatement getDDLastEpoch{_stmtGetDDLastEpoch};
    if (getDDLastEpoch.executeStep() != SQLITE_ROW) return 0;
    return static_cast<unsigned int>(getDDLastEpoch.getColumnInt(0));
}

unsigned int Database::getDigiDollarSyncHeight() {
    int value = getFlagInt("ddSyncHeight", 0);
    return (value < 0) ? 0 : static_cast<unsigned int>(value);
}

void Database::setDigiDollarSyncHeight(unsigned int height) {
    setFlagInt("ddSyncHeight", static_cast<int>(height));
}

int Database::getRangeOverflowRepairFrom() {
    return getFlagInt("rangeOverflowRepairFrom", 0);
}

void Database::setRangeOverflowRepairFrom(int height) {
    setFlagInt("rangeOverflowRepairFrom", height);
}

/*
██╗  ██╗██╗   ██╗ ██████╗
██║ ██╔╝╚██╗ ██╔╝██╔════╝
█████╔╝  ╚████╔╝ ██║
██╔═██╗   ╚██╔╝  ██║
██║  ██╗   ██║   ╚██████╗
╚═╝  ╚═╝   ╚═╝    ╚═════╝
 */

/**
 * Records a KYC association for an address (country, name, verifying hash, and
 * the height it was created). Ignored if a record for the address already exists.
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::addKYC(const string& address, const string& country, const string& name, const string& hash,
                      unsigned int height) {
    LockedStatement addKYC{_stmtAddKYC};
    Blob blobTXID = Blob(hash);
    addKYC.bindText(1, address);
    addKYC.bindText(2, country);
    addKYC.bindText(3, name);
    addKYC.bindBlob(4, blobTXID);
    addKYC.bindInt(5, height);
    int rc = addKYC.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Marks an address's KYC record as revoked at the given height.
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::revokeKYC(const string& address, unsigned int height) {
    LockedStatement revokeKYC{_stmtRevokeKYC};
    revokeKYC.bindInt(1, height);
    revokeKYC.bindText(2, address);
    int rc = revokeKYC.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Returns the KYC record for an address. If no record exists, returns a KYC
 * object holding only the address (i.e. an un-verified/empty record).
 * @param address
 * @return
 */
KYC Database::getAddressKYC(const string& address) {
    LockedStatement getKYC{_stmtGetKYC};
    getKYC.bindText(1, address);
    int rc = getKYC.executeStep();
    if (rc != SQLITE_ROW) {
        return {
                address};
    }
    Blob hash = getKYC.getColumnBlob(2);
    return {
            address,
            getKYC.getColumnText(0),
            getKYC.getColumnText(1),
            hash.toHex(),
            static_cast<unsigned int>(getKYC.getColumnInt(3)),
            getKYC.getColumnInt(4)};
}

/*
██╗   ██╗ ██████╗ ████████╗███████╗
██║   ██║██╔═══██╗╚══██╔══╝██╔════╝
██║   ██║██║   ██║   ██║   █████╗
╚██╗ ██╔╝██║   ██║   ██║   ██╔══╝
 ╚████╔╝ ╚██████╔╝   ██║   ███████╗
  ╚═══╝   ╚═════╝    ╚═╝   ╚══════╝
 */

/**
 * Records votes to database
 */
void Database::addVote(const string& address, unsigned int assetIndex, uint64_t count, unsigned int height) {
    LockedStatement addVote{_stmtAddVote};
    addVote.bindInt(1, assetIndex);
    addVote.bindText(2, address);
    addVote.bindInt(3, height);
    addVote.bindInt64(4, count);
    addVote.bindInt64(5, count);
    int rc = addVote.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
}

/**
 * Prune vote history under(not including) height
 * @param height
 */
void Database::pruneVote(unsigned int height) {
    struct entries {
        unsigned int assetIndex;
        string address;
        unsigned int count;
        unsigned int height;
    };

    //we need to keep the sum of all votes we are pruning so lets add them up
    vector<entries> keep;
    {
        LockedStatement getVoteCountAtHeight{_stmtGetVoteCountAtHeight};
        getVoteCountAtHeight.bindInt(1, height);
        while (getVoteCountAtHeight.executeStep() == SQLITE_ROW) {
            keep.emplace_back(entries{
                    static_cast<unsigned int>(getVoteCountAtHeight.getColumnInt(0)),
                    getVoteCountAtHeight.getColumnText(1),
                    static_cast<unsigned int>(getVoteCountAtHeight.getColumnInt(2)),
                    static_cast<unsigned int>(getVoteCountAtHeight.getColumnInt(3))});
        }
    }

    //delete from votes where height<pruneHeight
    {
        LockedStatement pruneVote{_stmtPruneVote};
        pruneVote.bindInt(1, height);
        int rc = pruneVote.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedDelete();
        }
    }

    //mark blocks that can't be rolled back anymore
    {
        LockedStatement removeNonReachable{_stmtRemoveNonReachable};
        removeNonReachable.bindInt(1, height);
        int rc = removeNonReachable.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedUpdate();
        }
    }

    //insert kept values
    if (!keep.empty()) {
        for (entries& kept: keep) {
            addVote(kept.address, kept.assetIndex, kept.count, kept.height);
        }
    }

    //set was pruned flag
    setBeenPrunedVoteHistory(height);
}

/**
 * Returns current vote count
 * @param assetIndex
 * @return
 */
std::vector<VoteCount> Database::getVoteCounts(unsigned int assetIndex) {
    LockedStatement getVoteCount{_stmtGetVoteCount};
    getVoteCount.bindInt(1, assetIndex);
    vector<VoteCount> votes;
    while (getVoteCount.executeStep() == SQLITE_ROW) {
        votes.emplace_back(VoteCount{
                getVoteCount.getColumnText(0),
                static_cast<unsigned int>(getVoteCount.getColumnInt64(1)),
        });
    }
    return votes;
}

/*
██╗██████╗ ███████╗███████╗
██║██╔══██╗██╔════╝██╔════╝
██║██████╔╝█████╗  ███████╗
██║██╔═══╝ ██╔══╝  ╚════██║
██║██║     ██║     ███████║
╚═╝╚═╝     ╚═╝     ╚══════╝
 */


/**
 * Registers a named callback that IPFS jobs can reference by symbol so the
 * callback survives being stored in the database. The symbol must be non-empty
 * and must not begin with '_' (that prefix is reserved for internal/promise
 * callbacks that are cleared on restart).
 * Possible Errors:
 *  std::out_of_range for an invalid symbol
 */
void Database::registerIPFSCallback(const string& callbackSymbol, const IPFSCallbackFunction& callback) {
    //make sure valid name
    if ((callbackSymbol.empty()) || (callbackSymbol[0] == '_')) {
        throw out_of_range("Invalid callback symbol");
    }

    //register callback
    std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
    ipfsCallbacks()[callbackSymbol] = callback;
}


/**
 * Looks up a previously registered IPFS callback by its symbol.
 * @param callbackSymbol
 * @return reference to the stored callback
 * Possible Errors:
 *  std::out_of_range if no callback is registered under that symbol
 */
IPFSCallbackFunction Database::getIPFSCallback(const string& callbackSymbol) {
    std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
    auto it = ipfsCallbacks().find(callbackSymbol);
    if (it == ipfsCallbacks().end()) throw std::out_of_range("Non existent callback");
    return it->second; // returns a copy - safe to invoke after the lock releases
}

/**
 * Returns the number of pending jobs to be executed on IPFS network
 * @return
 */
unsigned int Database::getIPFSJobCount() {
    LockedStatement numberOfIPFSJobs{_stmtNumberOfIPFSJobs};
    int rc = numberOfIPFSJobs.executeStep();
    if (rc != SQLITE_ROW) {
        throw exceptionFailedSelect();
    }
    return numberOfIPFSJobs.getColumnInt(0);
}

/**
 * Gets the next IPFS job that can be processed
 * @param jobIndex - number to refer back to this job for updating it
 * @param cid - cid of the file that should be downloaded or pinned
 * @param sync - string that represents what order jobs should be done in
 *                  "pin", "_", or "" can be done in any order any other value must be done in sequential order by jobIndex for matching sync values
 *                  "pin" means the job is to be pinned not downloaded
 *                  "_" means a promise has been made for this job and that the job will be canceled if the app closes
 *                  "" means there is no callback
 * @param extra - a string that can be used for any purpose by the caller
 * @param maxSleep - ms left before the job's deadline. UINT_MAX = no deadline, 0 = the deadline
 *                   has already passed and the job must be failed rather than run
 * @param callback - callback function to be run when done.
 * @param callbackSymbol - the registry key the callback came from; hand it back to removeIPFSJob
 */
void Database::getNextIPFSJob(unsigned int& jobIndex, string& cid, string& sync, string& extra, unsigned int& maxSleep,
                              IPFSCallbackFunction& callback, string& callbackSymbol) {
    //make sure only 1 thread can call at a time
    std::lock_guard<std::mutex> lock(_mutexGetNextIPFSJob);

    //Everything below may write (expired pauses, the job lock). While the analyzer has a
    //transaction open those writes would land inside it and be undone by a rollback, so
    //wait a little for it to commit (one block's worth of work), and failing that report
    //"no job this pass" - the worker polls again shortly. Bounded, so a long rewind can't
    //park the workers here.
    OutsideWrite writeToken(*this, IPFS_JOB_GATE_WAIT_MS);
    if (!writeToken.acquired()) {
        jobIndex = 0;
        return;
    }

    //clear pauses that are done
    bool removed = false;
    uint64_t currentTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
    {
        //look through ram paused list and see if any ready to be unpaused
        std::lock_guard<std::mutex> pausedLock(_ipfsPausedMutex);
        auto it = _ipfsCurrentlyPaused.begin();
        while (it != _ipfsCurrentlyPaused.end()) {
            if (it->second < currentTime) {
                removed = true;
                it = _ipfsCurrentlyPaused.erase(it);
            } else {
                it++;
            }
        }
    }

    //clear from database
    if (removed) {
        LockedStatement clearIPFSPause{_stmtClearIPFSPause};
        clearIPFSPause.bindInt64(1, currentTime);
        int rc = clearIPFSPause.executeStep();
        //Same reasoning as the job lock below: this is housekeeping on a 100ms
        //poll, so losing a race with a long analyzer transaction is expected and
        //not worth a CRITICAL. The in-RAM entries were already dropped above, so
        //a skipped DELETE leaves expired rows in the table until the next entry
        //expires - harmless, because the statement sweeps by time rather than by
        //id and so clears the stragglers along with it, and every reader filters
        //on time anyway. Only a real error is worth raising.
        if ((rc != SQLITE_DONE) && (rc != SQLITE_BUSY) && (rc != SQLITE_LOCKED)) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedUpdate();
        }
    }

    //lookup the next job(if there is one)
    uint64_t maxTime;
    {
        LockedStatement getNextIPFSJob{_stmtGetNextIPFSJob};
        int rc = getNextIPFSJob.executeStep();
        if (rc != SQLITE_ROW) {
            jobIndex = 0; //signal there are no new jobs
            return;
        }
        jobIndex = getNextIPFSJob.getColumnInt(0);
        sync = getNextIPFSJob.getColumnText(1);
        cid = getNextIPFSJob.getColumnText(2);
        extra = getNextIPFSJob.getColumnText(3);
        callbackSymbol = getNextIPFSJob.getColumnText(4);

        //get max time
        currentTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        maxTime = getNextIPFSJob.getColumnInt64(5);
    }
    if (maxTime == 0) {
        //if null return forever
        maxSleep = std::numeric_limits<unsigned int>::max();
    } else if (currentTime >= maxTime) {
        //already expired.  0 tells the worker to fail it straight away (callback with
        //failed=true) - it used to be read as "no deadline", so a promise whose caller had
        //given up got the full hour-long download and, on a timeout, was paused without its
        //callback ever firing: the waiting rpc call never got an answer
        maxSleep = 0;
    } else {
        uint64_t left = maxTime - currentTime;
        maxSleep = (left >= std::numeric_limits<unsigned int>::max())
                           ? std::numeric_limits<unsigned int>::max() - 1
                           : static_cast<unsigned int>(left);
    }


    //look up callback function.  "_" on its own is the old one-shot form keyed by jobIndex;
    //addIPFSJobPromise now stores a unique "_p<n>" key that it registered before the job
    //became visible
    if (callbackSymbol == "_") {
        callbackSymbol += to_string(jobIndex);
    }
    {
        std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
        //find, not operator[]: indexing inserted an empty std::function for an unknown key,
        //which then threw bad_function_call on the worker thread
        auto it = ipfsCallbacks().find(callbackSymbol);
        if (it != ipfsCallbacks().end()) {
            callback = it->second;
        } else {
            callback = ipfsCallbacks()[""]; //the do-nothing callback - the job itself still runs
        }
    }


    //lock the sync if not pin or non synchronized
    int rc;
    if ((sync == "pin") || (sync == "_") || (sync.empty())) {
        LockedStatement setIPFSLockJob{_stmtSetIPFSLockJob};
        setIPFSLockJob.bindInt(1, jobIndex);
        rc = setIPFSLockJob.executeStep();
    } else {
        LockedStatement setIPFSLockSync{_stmtSetIPFSLockSync};
        setIPFSLockSync.bindText(1, sync);
        rc = setIPFSLockSync.executeStep();
    }
    //Contention is NOT an error here. The IPFS worker polls this every 100ms, so
    //it collides with any long write transaction the analyzer is running. There is
    //a 5s busy_timeout, but a DigiDollar activation rewind deletes ~179k blocks
    //worth of rows across nine tables in ONE transaction and comfortably outlasts
    //it - which surfaced in the field as
    //    CRITICAL: Threaded mainFunction exception: Database Exception: Update failed
    //~21s into the rewind. IPFS inherits Threaded, so its exception reads exactly
    //like an analyzer failure. It self-healed on the next poll, but it was logged
    //CRITICAL and looked like data loss during a migration.
    //
    //Report "no job this pass" instead: we did NOT take the lock, so we must not
    //hand the caller a job it would process unlocked. The worker sleeps 100ms and
    //retries, which is exactly the right behaviour while another writer holds the
    //database. Same treatment as the SQLITE_LOCKED/SQLITE_BUSY path further down.
    if ((rc == SQLITE_BUSY) || (rc == SQLITE_LOCKED)) {
        jobIndex = 0;
        return;
    }
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Temporarily pauses IPFS job processing until now + pauseLengthInMilliSeconds.
 * For unordered jobs ("pin"/"unpin"/"_"/"") only the given jobIndex is paused;
 * for ordered sync groups the whole sync value is paused (and mirrored into the
 * RAM paused list). Also unlocks the affected job(s).
 * Possible Errors:
 *  exceptionFailedDelete
 */
void Database::pauseIPFSSync(unsigned int jobIndex, const string& sync, unsigned int pauseLengthInMilliSeconds) {
    OutsideWrite writeToken(*this); //never inside the analyzer's transaction (see _txGateMutex)

    //get current time
    uint64_t currentTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
    uint64_t unpauseTime = currentTime + pauseLengthInMilliSeconds;

    //update database
    int rc;
    if ((sync == "pin") || (sync == "_") || (sync.empty())) { //handle jobs that are non ordered
        LockedStatement setIPFSPauseJob{_stmtSetIPFSPauseJob};
        setIPFSPauseJob.bindInt64(1, unpauseTime);
        setIPFSPauseJob.bindInt(2, jobIndex);
        rc = setIPFSPauseJob.executeStep();
    } else {
        LockedStatement setIPFSPauseSync{_stmtSetIPFSPauseSync};
        setIPFSPauseSync.bindInt64(1, unpauseTime);
        setIPFSPauseSync.bindText(2, sync);
        rc = setIPFSPauseSync.executeStep();

        //update ram
        if (rc == SQLITE_DONE) {
            std::lock_guard<std::mutex> pausedLock(_ipfsPausedMutex);
            _ipfsCurrentlyPaused.emplace_back(sync, unpauseTime);
        }
    }
    if (rc != SQLITE_DONE) { //there should always be one
        handleSpecialErrors(__LINE__);
        throw exceptionFailedDelete(); //failed to check database
    }
}

/**
 * This function is only meant to be called by IPFS thread and assumes that the job is not paused since it was just executed
 * @param jobIndex
 * @param sync
 * @param callbackSymbol - the key getNextIPFSJob returned.  One-shot ("_" prefixed) callbacks
 *                         are dropped from the registry along with the job
 */
void Database::removeIPFSJob(unsigned int jobIndex, const string& sync, const string& callbackSymbol) {
    OutsideWrite writeToken(*this); //never inside the analyzer's transaction (see _txGateMutex)

    //make sure only 1 thread can call at a time
    std::lock_guard<std::mutex> lock(_mutexRemoveIPFSJob);

    //remove from database
    {
        LockedStatement clearNextIPFSJob{_stmtClearNextIPFSJob_a};
        clearNextIPFSJob.bindInt(1, jobIndex);
        int rc = clearNextIPFSJob.executeStep();
        if (rc != SQLITE_DONE) { //there should always be one
            handleSpecialErrors(__LINE__);
            throw exceptionFailedSQLCommand(); //failed to delete or unlock
        }
    }
    {
        LockedStatement clearNextIPFSJob{_stmtClearNextIPFSJob_b};
        clearNextIPFSJob.bindText(1, sync);
        int rc = clearNextIPFSJob.executeStep();
        if (rc != SQLITE_DONE) { //there should always be one
            handleSpecialErrors(__LINE__);
            throw exceptionFailedSQLCommand(); //failed to delete or unlock
        }
    }

    //remove callback from ram if temp callback.  Keyed on the callback symbol: this used to
    //test sync=="_", but promise jobs are queued with sync "" - so every promise's callback
    //(and the promise and everything it captured) stayed in the registry until restart
    if (!callbackSymbol.empty() && (callbackSymbol[0] == '_')) {
        std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
        ipfsCallbacks().erase(callbackSymbol == "_" ? "_" + to_string(jobIndex) : callbackSymbol);
    }
}

/**
 * Add a job to the IPFS job list
 * @param cid - cid of the file that should be downloaded or pinned
 * @param sync - string that represents what order jobs should be done in
 *                  "pin", "unpin", "_", or "" can be done in any order any other value must be done in sequential order by jobIndex for matching sync values
 *                  "pin" means the job is to be pinned not downloaded
 *                  "unpin" means the job is to unpinned not downloaded
 *                  "_" means a promise has been made for this job and that the job will be canceled if the app closes
 *                  "" means there is no callback
 * @param extra - a string that can be used for any purpose by the caller
 * @param maxSleep - 0 for no max or time in ms
 * @param callbackSymbol - string representing a registered function
 * @return
 */
unsigned int
Database::addIPFSJob(const string& cid, const string& sync, const string& extra, unsigned int maxSleep,
                     const string& callbackSymbol) {
    //from any thread but the analyzer's own, wait out an open analyzer transaction rather
    //than join it - a rollback would silently drop the job (see _txGateMutex)
    OutsideWrite writeToken(*this);

    //see if paused
    uint64_t pause = 0;
    {
        std::lock_guard<std::mutex> pausedLock(_ipfsPausedMutex);
        for (const pair<std::string, uint64_t>& pausePair: _ipfsCurrentlyPaused) {
            //just in case there are more than one pause in ram use the greater value
            if ((pausePair.first == sync) && (pausePair.second > pause)) {
                pause = pausePair.second;
            }
        }
    }

    //add type download to database
    LockedStatement insertIPFSJob{_stmtInsertIPFSJob};
    insertIPFSJob.bindText(1, sync);
    insertIPFSJob.bindText(2, cid);
    insertIPFSJob.bindText(3, extra);
    insertIPFSJob.bindText(4, callbackSymbol);
    if (pause != 0) {
        insertIPFSJob.bindInt64(5, pause);
    } else {
        insertIPFSJob.bindNull(5);
    }
    if (maxSleep == 0) {
        insertIPFSJob.bindNull(6);
    } else {
        uint64_t currentTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
        insertIPFSJob.bindInt64(6, currentTime + maxSleep);
    }

    int rc = insertIPFSJob.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
    return sqlite3_last_insert_rowid(_db);
}

using IPFSCallbackFunction = std::function<void(const std::string&, const std::string&, const std::string&,
                                                bool failed)>;
vector<tuple<string, string, IPFSCallbackFunction>> toDoLater;

/**
 * Adds an IPFS job and returns a promise that is fulfilled with the fetched
 * content when the job completes, or set with an IPFS::exceptionTimeout if it
 * fails. Registers a temporary "_"-prefixed callback for the job.
 * @param cid
 * @param sync
 * @param maxTime - max ms to wait (0 = forever)
 * @return
 */
future<string> Database::addIPFSJobPromise(const string& cid, const string& sync, unsigned int maxTime) {
    // Heap-allocate the promise so its lifetime is independent of this stack
    // frame. The worker-thread callback captures the shared_ptr BY VALUE and
    // fulfills the SAME shared state the returned future waits on - no reliance
    // on NRVO, no dangling reference to a moved-from local promise. (audit M4)
    auto resultPtr = std::make_shared<promise<string>>();
    future<string> fut = resultPtr->get_future();

    //Register the callback BEFORE the job exists. It used to be registered under
    //"_<jobIndex>" after the INSERT returned, so a worker could pick the job up in between,
    //find no callback and fail it silently - and the jobIndex came from
    //sqlite3_last_insert_rowid on a connection every thread inserts through, so it could
    //even be another thread's row. A process-unique key needs neither.
    static std::atomic<uint64_t> nextPromiseId{1};
    const string callbackSymbol = "_p" + to_string(nextPromiseId++);
    {
        std::lock_guard<std::mutex> lk(ipfsCallbacksMutex()); // (audit M5)
        ipfsCallbacks()[callbackSymbol] = [resultPtr](const string& cid, const string& extra,
                                                      const string& content, bool failed) {
            try {
                if (failed) {
                    resultPtr->set_exception(std::make_exception_ptr(IPFS::exceptionTimeout()));
                } else {
                    resultPtr->set_value(content);
                }
            } catch (const std::future_error&) {
                //already settled - a second run of the job must not throw on a worker thread
            }
        };
    }

    //add job to the database
    try {
        addIPFSJob(cid, sync, "", maxTime, callbackSymbol);
    } catch (...) {
        std::lock_guard<std::mutex> lk(ipfsCallbacksMutex());
        ipfsCallbacks().erase(callbackSymbol);
        throw;
    }

    return fut;
}

/*
██████╗  ██████╗ ███╗   ███╗ █████╗ ██╗███╗   ██╗
██╔══██╗██╔═══██╗████╗ ████║██╔══██╗██║████╗  ██║
██║  ██║██║   ██║██╔████╔██║███████║██║██╔██╗ ██║
██║  ██║██║   ██║██║╚██╔╝██║██╔══██║██║██║╚██╗██║
██████╔╝╚██████╔╝██║ ╚═╝ ██║██║  ██║██║██║ ╚████║
╚═════╝  ╚═════╝ ╚═╝     ╚═╝╚═╝  ╚═╝╚═╝╚═╝  ╚═══╝
 */

/**
 * Marks a DigiByte-Domain as revoked. Should only be called by DigiByteDomain.
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::revokeDomain(const string& domain) {
    OutsideWrite writeToken(*this); //IPFS worker thread: not inside the analyzer's transaction, whose rollback would undo it after the job is gone
    LockedStatement revokeDomain{_stmtRevokeDomain};
    revokeDomain.bindText(1, domain);
    int rc = revokeDomain.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Maps a DigiByte-Domain name to the assetId that controls it (ignored if the
 * domain already exists). Should only be called by DigiByteDomain.
 * Possible Errors:
 *  exceptionFailedUpdate
 */
void Database::addDomain(const string& domain, const string& assetId) {
    OutsideWrite writeToken(*this); //IPFS worker thread: not inside the analyzer's transaction, whose rollback would undo it after the job is gone
    LockedStatement addDomain{_stmtAddDomain};
    addDomain.bindText(1, domain);
    addDomain.bindText(2, assetId);
    int rc = addDomain.executeStep();
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        throw exceptionFailedUpdate();
    }
}

/**
 * Returns the assetId controlling a DigiByte-Domain.
 * @param domain
 * @param returnErrorIfRevoked - if true (default) throw when the domain is revoked
 * @return
 * Possible Errors:
 *  DigiByteDomain::exceptionUnknownDomain, DigiByteDomain::exceptionRevokedDomain
 */
string Database::getDomainAssetId(const std::string& domain, bool returnErrorIfRevoked) {
    LockedStatement getDomainAssetId{_stmtGetDomainAssetId};
    getDomainAssetId.bindText(1, domain);
    int rc = getDomainAssetId.executeStep();

    if (rc != SQLITE_ROW) throw DigiByteDomain::exceptionUnknownDomain();
    if (returnErrorIfRevoked && (getDomainAssetId.getColumnInt(1) == true)) {
        throw DigiByteDomain::exceptionRevokedDomain();
    }
    return getDomainAssetId.getColumnText(0);
}

/**
 * Returns true if assetId is any of the domain-master assets (current or any
 * historical one), which are the assets authorized to publish domain mappings.
 */
bool Database::isMasterDomainAssetId(const std::string& assetId) const {
    std::lock_guard<std::mutex> lk(_masterDomainMutex);   // (B-DB4)
    for (const string& id: _masterDomainAssetId) {
        if (id == assetId) return true;
    }
    return false;
}

/**
 * Returns true only if assetId is the currently active domain-master asset
 * (the most recent one in the master list).
 */
bool Database::isActiveMasterDomainAssetId(const std::string& assetId) const {
    std::lock_guard<std::mutex> lk(_masterDomainMutex);   // (B-DB4)
    return (!_masterDomainAssetId.empty() && _masterDomainAssetId.back() == assetId);
}

/**
 * Rotates the active domain-master asset to assetId: deactivates the previously
 * active master in the domainsMasters table, inserts/activates the new one, and
 * appends it to the RAM master list (making it the active one).
 * Possible Errors:
 *  exceptionFailedUpdate, exceptionFailedInsert
 */
void Database::setMasterDomainAssetId(const string& assetId) {
    OutsideWrite writeToken(*this); //IPFS worker thread: not inside the analyzer's transaction, whose rollback would undo it after the job is gone
    // Snapshot the current active master under the lock, then do the DB writes
    // with the lock released (leaf lock never held across a DB call). (B-DB4)
    std::string lastDomain;
    {
        std::lock_guard<std::mutex> lk(_masterDomainMutex);
        lastDomain = _masterDomainAssetId.empty() ? "" : _masterDomainAssetId.back();
    }
    {
        LockedStatement setDomainMasterAssetId{_stmtSetDomainMasterAssetId_a};
        setDomainMasterAssetId.bindText(1, lastDomain);
        int rc = setDomainMasterAssetId.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedUpdate();
        }
    }
    LockedStatement setDomainMasterAssetId{_stmtSetDomainMasterAssetId_b};
    setDomainMasterAssetId.bindText(1, assetId);
    int rc = setDomainMasterAssetId.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
    {
        std::lock_guard<std::mutex> lk(_masterDomainMutex);   // (B-DB4)
        _masterDomainAssetId.push_back(assetId);
    }
}

void Database::setDomainCompromised() {
    setMasterDomainAssetId("");
}

bool Database::isDomainCompromised() const {
    std::lock_guard<std::mutex> lk(_masterDomainMutex);   // (B-DB4)
    return (_masterDomainAssetId.empty() || _masterDomainAssetId.back().empty());
}

/**
 * Resolves a DigiByte-Domain to the address that currently holds its
 * controlling asset (the first/only holder).
 * @param domain
 * @return
 * Possible Errors:
 *  DigiByteDomain::exceptionBurnedDomain if the controlling asset has no holders
 *  (plus errors from getDomainAssetId/getAssetIndex)
 */
std::string Database::getDomainAddress(const string& domain) {
    string assetId = getDomainAssetId(domain);
    uint64_t assetIndex = getAssetIndex(assetId);
    vector<AssetHolder> holders = getAssetHolders(assetIndex);
    if (holders.empty()) throw DigiByteDomain::exceptionBurnedDomain();
    return holders[0].address;
}

/*
██╗  ██╗███████╗██╗     ██████╗ ███████╗██████╗ ███████╗
██║  ██║██╔════╝██║     ██╔══██╗██╔════╝██╔══██╗██╔════╝
███████║█████╗  ██║     ██████╔╝█████╗  ██████╔╝███████╗
██╔══██║██╔══╝  ██║     ██╔═══╝ ██╔══╝  ██╔══██╗╚════██║
██║  ██║███████╗███████╗██║     ███████╗██║  ██║███████║
╚═╝  ╚═╝╚══════╝╚══════╝╚═╝     ╚══════╝╚═╝  ╚═╝╚══════╝
*/
/**
 * Default sqlite3_exec row callback: prints each "column = value" pair to
 * stdout. Used for one-off exec statements where output is not consumed.
 */
int Database::defaultCallback(void* NotUsed, int argc, char** argv, char** azColName) {
    {
        int i;
        for (i = 0; i < argc; i++) {
            printf("%s = %s\n", azColName[i], argv[i] ? argv[i] : "NULL");
        }
        printf("\n");
        return 0;
    }
}

/**
* Repins all files we should be pinning
*/
void Database::repinPermanent(unsigned int poolIndex) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    //repin all asset main meta data
    {
        LockedStatement repinAssets{_stmtRepinAssets};
        int rc = repinAssets.executeStep();
        if (rc != SQLITE_DONE) {
            handleSpecialErrors(__LINE__);
            throw exceptionFailedInsert(__LINE__);
        }
    }

    //repin all files that are part of specific pool
    LockedStatement repinPermanentSpecific{_stmtRepinPermanentSpecific};
    repinPermanentSpecific.bindInt(1, poolIndex);
    int rc = repinPermanentSpecific.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
}

/**
* Unpins all files that are part of a specific psp but not part of psp we are still subscribed to
* @param poolIndex
*/
void Database::unpinPermanent(unsigned int poolIndex) {
    PermanentStoragePoolList* pools = AppMain::GetInstance()->getPermanentStoragePoolList();
    bool subscribedToAny = false;
    for (const auto& pool: *pools) {
        if (pool->subscribed()) {
            subscribedToAny = true;
            break;
        }
    }

    string sql = "INSERT OR IGNORE INTO ipfs (sync, lock, cid, extra, callback, pause, maxTime) SELECT 'unpin', 0, cid, '', '', NULL, NULL FROM pspFiles WHERE \"poolIndex\" = ?";
    if (subscribedToAny) {
        sql += " AND \"cid\" NOT IN (SELECT \"cid\" FROM pspFiles WHERE ";
        for (const auto& pool: *pools) {
            if (pool->subscribed()) {
                sql += "\"poolIndex\"=? OR ";
            }
        }
        sql = sql.substr(0, sql.length() - 4); //remove extra " OR "
        sql += ")";
    }
    sql += ";";


    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    //Prepared and bound: sqlite3_exec cannot bind parameters, so every ? ran as NULL,
    //"poolIndex" = NULL matched nothing, and nothing was ever unpinned.
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc == SQLITE_OK) {
        int param = 1;
        sqlite3_bind_int64(stmt, param++, poolIndex);
        if (subscribedToAny) {
            for (const auto& pool: *pools) {
                if (pool->subscribed()) sqlite3_bind_int64(stmt, param++, pool->getPoolIndex());
            }
        }
        rc = sqlite3_step(stmt);
    }
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        sqlite3_finalize(stmt);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
    sqlite3_finalize(stmt);
}

/**
* Adds a cid to permanent list
* @param cid
*/
void Database::addToPermanent(unsigned int poolIndex, const string& cid) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    if (cid.empty()) return;
    LockedStatement insertPermanent{_stmtInsertPermanent};
    insertPermanent.bindText(1, cid);
    insertPermanent.bindInt(2, poolIndex);
    int rc = insertPermanent.executeStep();
    if (rc != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
}

/**
 * Removes a cid from a pool's permanent (pspFiles) list. If unpin is true and
 * the cid is no longer referenced by any pool, queues an "unpin" IPFS job.
 * @param poolIndex
 * @param cid
 * @param unpin
 */
void Database::removeFromPermanent(unsigned int poolIndex, const std::string& cid, bool unpin) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    //remove from database
    {
        LockedStatement deletePermanent{_stmtDeletePermanent};
        deletePermanent.bindText(1, cid);
        deletePermanent.bindInt(2, poolIndex);
        deletePermanent.executeStep();
    }

    //unpin if not in database anymore
    if (!unpin) return;

    //see if asset still present
    LockedStatement isInPermanent{_stmtIsInPermanent};
    isInPermanent.bindText(1, cid);
    if (isInPermanent.executeStep() == SQLITE_ROW) return;

    //add asset to be unpinned
    addIPFSJob(cid, "unpin");
}

/**
 * Records that an asset (by assetIndex) belongs to a Permanent Storage Pool.
 * Ignored if the membership already exists.
 * Possible Errors:
 *  exceptionFailedInsert
 */
void Database::addAssetToPool(unsigned int poolIndex, unsigned int assetIndex) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    LockedStatement addAssetToPool{_stmtAddAssetToPool};
    addAssetToPool.bindInt(1, assetIndex);
    addAssetToPool.bindInt(2, poolIndex);

    if (addAssetToPool.executeStep() != SQLITE_DONE) {
        throw exceptionFailedInsert(__LINE__);
    }
}

/**
 * Removes every assetIndex matching assetId from the given pool (pspAssets). If
 * unpin is true, any of those assets no longer belonging to any pool have their
 * cid queued for an "unpin" IPFS job.
 * @param poolIndex
 * @param assetId
 * @param unpin
 */
void Database::removeAssetFromPool(unsigned int poolIndex, const std::string& assetId, bool unpin) {
    OutsideWrite writeToken(*this); //not inside the analyzer's transaction (see _txGateMutex)
    //make list of assetIndex we will remove and there cid
    vector<pair<unsigned int, string>> toDelete;
    {
        LockedStatement pspFindBadAsset{_stmtPSPFindBadAsset};
        pspFindBadAsset.bindText(1, assetId);
        pspFindBadAsset.bindInt(2, poolIndex);
        while (pspFindBadAsset.executeStep() == SQLITE_ROW) {
            unsigned int assetIndex = pspFindBadAsset.getColumnInt(0);
            string cid = pspFindBadAsset.getColumnText(1);
            toDelete.emplace_back(make_pair(assetIndex, cid));
        }
    }

    //remove from database
    {
        LockedStatement pspDeleteBadAsset{_stmtPSPDeleteBadAsset};
        pspDeleteBadAsset.bindText(1, assetId);
        pspDeleteBadAsset.bindInt(2, poolIndex);
        pspDeleteBadAsset.executeStep();
    }

    //unpin if not in database anymore
    if (!unpin) return;
    for (auto pair: toDelete) {
        //see if asset still present
        unsigned int assetIndex = pair.first;
        LockedStatement isAssetInAPool{_stmtIsAssetInAPool};
        isAssetInAPool.bindInt(1, assetIndex);
        if (isAssetInAPool.executeStep() == SQLITE_ROW) continue;

        //add asset to be unpinned
        addIPFSJob(pair.second, "unpin");
    }
}

/**
 * Returns true if the asset is a member of the specified pool.
 */
bool Database::isAssetInPool(unsigned int poolIndex, unsigned int assetIndex) {
    LockedStatement isAssetInPool{_stmtIsAssetInPool};
    isAssetInPool.bindInt(1, assetIndex);
    isAssetInPool.bindInt(2, poolIndex);

    return (isAssetInPool.executeStep() == SQLITE_ROW);
}
/**
 * Returns true if the asset is a member of any pool.
 */
bool Database::isAssetInPool(unsigned int assetIndex) {
    LockedStatement isAssetInPool{_stmtIsAssetInAPool};
    isAssetInPool.bindInt(1, assetIndex);

    return (isAssetInPool.executeStep() == SQLITE_ROW);
}
/**
 * Returns the poolIndex of every pool the asset belongs to.
 */
std::vector<int> Database::listPoolsAssetIsIn(unsigned int assetIndex) {
    vector<int> pools;
    LockedStatement isAssetInPool{_stmtIsAssetInAPool};
    isAssetInPool.bindInt(1, assetIndex);

    while (isAssetInPool.executeStep() == SQLITE_ROW) {
        pools.emplace_back(isAssetInPool.getColumnInt(0));
    }
    return pools;
}
/**
 * Returns the distinct list of cids that make up a pool's permanent file set.
 */
std::vector<std::string> Database::getPSPFileList(unsigned int poolIndex) {
    LockedStatement fileLister{_stmtPSPFileList};
    fileLister.bindInt(1, poolIndex);
    vector<string> results;
    while (fileLister.executeStep() == SQLITE_ROW) {
        results.push_back(fileLister.getColumnText(0));
    }
    return results;
}

/*
███████╗████████╗ █████╗ ████████╗███████╗
██╔════╝╚══██╔══╝██╔══██╗╚══██╔══╝██╔════╝
███████╗   ██║   ███████║   ██║   ███████╗
╚════██║   ██║   ██╔══██║   ██║   ╚════██║
███████║   ██║   ██║  ██║   ██║   ███████║
╚══════╝   ╚═╝   ╚═╝  ╚═╝   ╚═╝   ╚══════╝
*/
/**
 * Returns true if algo stats can be produced - i.e. block history has not been
 * pruned (probed by trying to read block 1's hash).
 */
bool Database::canGetAlgoStats() {
    try {
        getBlockHash(1);
        return true;
    } catch (const exceptionDataPruned& e) {
        return false;
    }
}
/**
 * Returns true if address stats can be produced - requires algo stats to be
 * possible AND that neither UTXO history nor non-asset UTXO history was pruned
 * (both are needed to reconstruct per-address balances).
 */
bool Database::canGetAddressStats() {
    if (!canGetAlgoStats()) return false;
    return !(
            (getBeenPrunedUTXOHistory() > -1) ||
            (getBeenPrunedNonAssetUTXOHistory()));
}

/**
 * This function loops through chain data stored in database and computes stats on it 1 time frame at a time until it catches up with todays date
 * If there is not at least 10 block past the next time frame it will not process the stats for this period
 * @param timeFrame
 */
void Database::updateStats(unsigned int timeFrame) {
    //make sure can't be run twice at the same time. Uses its OWN mutex - it was
    //locking _mutexGetNextIPFSJob, which needlessly stalled every IPFS worker in
    //getNextIPFSJob for the whole (potentially long) stats build. (LOW)
    std::lock_guard<std::mutex> lock(_mutexUpdateStats);

    //return if stats are not possible do to pruning being on(no stats are possible if algo stats are not possible)
    if (!canGetAlgoStats()) return;

    Log* log = Log::GetInstance();
    const string flag = "statsBlockHeightEnd_" + to_string(timeFrame);

    //make sure indexes we need exist
    addStatsPerformanceIndexes();

    //get start block height
    unsigned int startHeight = 1;
    try {
        startHeight = getFlagInt(flag) + 1;
    } catch (const exceptionFailedSelect& e) {
        //first run so use height=1
    }

    //get end time of first block
    unsigned int endTime = getStatsEndTime(timeFrame, startHeight);

    //repair database in case there was a partial run
    //repairStats(timeFrame, endTime);

    //loop through database until up to current date
    unsigned int endHeight;
    while ((endHeight = getStatsEndBlockHeight(timeFrame, endTime)) != 0) {
        //write out what we are doing to debug log
        log->addMessage("Database::updateStats creating stats for blocks " + to_string(startHeight) + " to " + to_string(endHeight), Log::DEBUG);

        //update algo stats
        updateAlgoStats(timeFrame, endTime, startHeight, endHeight);

        //update if can do address stats
        if (canGetAddressStats()) updateAddressStats(timeFrame, endTime, startHeight, endHeight);

        //update DigiDollar stats
        updateDigiDollarStats(timeFrame, endTime, startHeight, endHeight);

        //update where we left off
        setFlagInt(flag, endHeight);
        endTime += timeFrame;
        startHeight = endHeight + 1;
    }
    log->addMessage("Database::updateStats complete", Log::DEBUG);
}
/**
 * Builds the DigiDollar stats for one time window.
 *
 * Unlike the algo and address stats this uses CREATE TABLE IF NOT EXISTS rather than keying table
 * creation off startHeight==1.  Any node that already has stats is well past block 1, so the
 * startHeight==1 test would never fire on an upgrade and the first insert would hit a missing
 * table.  Windows that ended before DigiDollar activated are skipped entirely rather than written
 * as rows of zeros, so the series starts where the data does.
 *
 * Every figure is a state-at-end-of-window snapshot except the four counters, which are activity
 * during the window.  Supply is derived from the utxo table rather than from minted minus redeemed
 * so it stays right even if a vault redemption was missed.
 */
void Database::updateDigiDollarStats(unsigned int timeFrame, unsigned int endTime, unsigned int startHeight,
                                     unsigned int endHeight) {
    const string timeStr = to_string(timeFrame);

    //nothing existed before activation - do not pad the series with empty rows
    if (endHeight < DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT) return;

    executeSQLStatement(
            "CREATE TABLE IF NOT EXISTS StatsDigiDollar_" + timeStr +
                    " (end_time INTEGER NOT NULL, supply INTEGER NOT NULL, collateral INTEGER NOT NULL,"
                    " vaults INTEGER NOT NULL, holders INTEGER NOT NULL, minted INTEGER NOT NULL,"
                    " redeemed INTEGER NOT NULL, mints INTEGER NOT NULL, redemptions INTEGER NOT NULL,"
                    " transfers INTEGER NOT NULL, price_min INTEGER, price_max INTEGER, price_avg REAL,"
                    " PRIMARY KEY(end_time));",
            exceptionFailedToCreateTable());

    const string startStr = to_string(startHeight);
    const string endStr = to_string(endHeight);

    // clang-format off
    executeSQLStatement(
        "INSERT OR REPLACE INTO StatsDigiDollar_" + timeStr +
        " (end_time, supply, collateral, vaults, holders, minted, redeemed, mints, redemptions, transfers,"
        "  price_min, price_max, price_avg) "
        "SELECT "
            "" + to_string(endTime) + ", "
            //state as at endHeight: created at or below it and either never spent or spent after it
            "(SELECT COALESCE(SUM(amount),0) FROM ddutxos WHERE heightCreated<=" + endStr +
                " AND (heightDestroyed IS NULL OR heightDestroyed>" + endStr + ")), "
            "(SELECT COALESCE(SUM(collateral),0) FROM ddvaults WHERE heightCreated<=" + endStr +
                " AND (heightRedeemed IS NULL OR heightRedeemed>" + endStr + ")), "
            "(SELECT COUNT(*) FROM ddvaults WHERE heightCreated<=" + endStr +
                " AND (heightRedeemed IS NULL OR heightRedeemed>" + endStr + ")), "
            "(SELECT COUNT(DISTINCT address) FROM ddutxos WHERE heightCreated<=" + endStr +
                " AND (heightDestroyed IS NULL OR heightDestroyed>" + endStr + ")), "
            //activity during the window
            "(SELECT COALESCE(SUM(minted),0) FROM ddvaults WHERE heightCreated BETWEEN " + startStr + " AND " + endStr + "), "
            "(SELECT COALESCE(SUM(minted),0) FROM ddvaults WHERE heightRedeemed BETWEEN " + startStr + " AND " + endStr + "), "
            "(SELECT COUNT(*) FROM ddvaults WHERE heightCreated BETWEEN " + startStr + " AND " + endStr + "), "
            "(SELECT COUNT(*) FROM ddvaults WHERE heightRedeemed BETWEEN " + startStr + " AND " + endStr + "), "
            //a transfer is any DigiDollar output created by a transaction that did not open a vault
            "(SELECT COUNT(DISTINCT u.txid) FROM ddutxos u WHERE u.heightCreated BETWEEN " + startStr + " AND " + endStr +
                " AND NOT EXISTS (SELECT 1 FROM ddvaults v WHERE v.txid=u.txid)"
                " AND NOT EXISTS (SELECT 1 FROM ddvaults r WHERE r.redeemedTXID=u.txid)), "
            //oracle price over the window
            "(SELECT MIN(price) FROM ddoracle WHERE height BETWEEN " + startStr + " AND " + endStr + "), "
            "(SELECT MAX(price) FROM ddoracle WHERE height BETWEEN " + startStr + " AND " + endStr + "), "
            "(SELECT AVG(price) FROM ddoracle WHERE height BETWEEN " + startStr + " AND " + endStr + ");",
        exceptionFailedInsert()
    );
    // clang-format on
}

std::vector<DigiDollarStats> Database::getDigiDollarStats(unsigned int start, unsigned int end,
                                                          unsigned int timeFrame) {
    updateStats(timeFrame);

    std::vector<DigiDollarStats> results;

    //the table only exists once a window past activation has been summarised
    std::string sql = "SELECT end_time, supply, collateral, vaults, holders, minted, redeemed, mints,"
                      " redemptions, transfers, price_min, price_max, price_avg FROM StatsDigiDollar_" +
                      std::to_string(timeFrame) + " WHERE end_time >= ? AND end_time <= ? ORDER BY end_time ASC";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return results; //no DigiDollar stats yet
    }
    sqlite3_bind_int(stmt, 1, start);
    sqlite3_bind_int64(stmt, 2, end); //64 bit: the default end time is the unsigned max sentinel
    while (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        DigiDollarStats stats;
        stats.time = sqlite3_column_int(stmt, 0);
        stats.supply = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        stats.collateral = static_cast<uint64_t>(sqlite3_column_int64(stmt, 2));
        stats.vaults = sqlite3_column_int(stmt, 3);
        stats.holders = sqlite3_column_int(stmt, 4);
        stats.minted = static_cast<uint64_t>(sqlite3_column_int64(stmt, 5));
        stats.redeemed = static_cast<uint64_t>(sqlite3_column_int64(stmt, 6));
        stats.mints = sqlite3_column_int(stmt, 7);
        stats.redemptions = sqlite3_column_int(stmt, 8);
        stats.transfers = sqlite3_column_int(stmt, 9);
        stats.priceMin = static_cast<uint64_t>(sqlite3_column_int64(stmt, 10));
        stats.priceMax = static_cast<uint64_t>(sqlite3_column_int64(stmt, 11));
        stats.priceAvg = sqlite3_column_double(stmt, 12);
        results.push_back(stats);
    }
    sqlite3_finalize(stmt);
    return results;
}

/**
 * To speed up stats calculation this adds some indexes to the database if they don't already exist
 */
void Database::addStatsPerformanceIndexes() {
    ChainAnalyzer* analyzer = AppMain::GetInstance()->getChainAnalyzer();
    addPerformanceIndex("blocks", "height");
    addPerformanceIndex("blocks", "time");
    if (canGetAddressStats()) {
        addPerformanceIndex("utxos", "assetIndex", "heightCreated");
        addPerformanceIndex("utxos", "assetIndex", "heightDestroyed");
    }
    while (!_performanceIndexes.empty()) {
        executePerformanceIndex(analyzer->_state);
        waitForSync(analyzer);
    }
}

/**
 * Figures out when the end time is of the current requested stat window.
 * @param timeFrame
 * @param beginHeight
 * @return
 */
unsigned int Database::getStatsEndTime(unsigned int timeFrame, unsigned int beginHeight) {
    //prep key variables
    string sql;
    sqlite3_stmt* stmt;
    int rc;

    //find what time, time frame ends at
    sql = "SELECT time FROM blocks WHERE height = " + to_string(beginHeight) + ";";
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int startTime = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    if (timeFrame == 0) return 0;   //guard integer division-by-zero (audit low)
    return ((startTime / timeFrame) + 1) * timeFrame;
}

/**
 * Returns the end height of the current stat window.
 * Will return 0 if there is not at least 10 blocks past this window.  This is to make sure the window is complete and unlikely to change
 * @param timeFrame
 * @param endTime
 * @return
 */
unsigned int Database::getStatsEndBlockHeight(unsigned int timeFrame, unsigned int endTime) {
    //prep key variables
    string sql;
    string timeStr = to_string(timeFrame);
    sqlite3_stmt* stmt;
    int rc;

    //find what height time frame ends at
    // clang-format off
    sql = "WITH MaxHeight AS ( "
            "SELECT MAX(height) AS max_height "
            "FROM blocks "
            "WHERE time < " + to_string(endTime) + " "
        ") "
        "SELECT "
            "CASE "
                "WHEN EXISTS (SELECT 1 FROM blocks WHERE height = (SELECT max_height FROM MaxHeight) + 10) "
                "THEN (SELECT max_height FROM MaxHeight) "
                "ELSE 0 "
            "END;";
    // clang-format on

    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int endHeight = sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);

    return endHeight;
}

/**
 * Generates algo stats table if not already existing and adds the time window to it
 * @param timeFrame
 * @param endTime
 * @param startHeight
 * @param endHeight
 */
void Database::updateAlgoStats(unsigned int timeFrame, unsigned int endTime, unsigned int startHeight, unsigned int endHeight) {
    //prep key variables
    string sql;
    string timeStr = to_string(timeFrame);

    //create Stats Algo Table
    if (startHeight == 1) {
        executeSQLStatement(
                "CREATE TABLE StatsAlgo_" + timeStr + " (end_time INTEGER NOT NULL,algo INTEGER NOT NULL,min_difficulty REAL NOT NULL, max_difficulty REAL NOT NULL, avg_difficulty REAL NOT NULL, num_blocks INTEGER NOT NULL, PRIMARY KEY(end_time, algo));",
                exceptionFailedToCreateTable());
    }

    //populate stats algo table
    // clang-format off
    executeSQLStatement(
        "INSERT INTO StatsAlgo_" + timeStr + " (end_time, algo, min_difficulty, max_difficulty, avg_difficulty, num_blocks) "
        "SELECT "
            "" + to_string(endTime) + ", "
            "b.algo, "
            "MIN(b.difficulty) AS min_difficulty, "
            "MAX(b.difficulty) AS max_difficulty, "
            "AVG(b.difficulty) AS avg_difficulty, "
            "COUNT(*) AS num_blocks "
        "FROM blocks b "
        "WHERE height BETWEEN " + to_string(startHeight) + " AND " + to_string(endHeight) + " "
        "GROUP BY b.algo "
        "HAVING COUNT(*) >0 "
        "ORDER BY algo ASC;",
        exceptionFailedInsert()
    );
    // clang-format on
}

/**
 * Computes and stores one time window of address statistics. Maintains a
 * running per-address balance table (StatsAddressSum_<timeFrame>) by folding in
 * the DigiByte/asset deltas that occurred in [startHeight,endHeight], then
 * derives and inserts a summary row (totals, funded-address buckets, addresses
 * created/used, with-assets, and quantum-unsafe counts) into
 * StatsAddress_<timeFrame>. Both tables are created on the first window.
 * @param timeFrame
 * @param endTime
 * @param startHeight
 * @param endHeight
 */
void Database::updateAddressStats(unsigned int timeFrame, unsigned int endTime, unsigned int startHeight, unsigned int endHeight) {
    struct Change {
        string address;
        int64_t digibyteChange;
        int64_t assetChange;
        bool spent;

        Change(const string& addr, uint64_t dChange, uint64_t aChange, bool s) : address(addr), digibyteChange(dChange), assetChange(aChange), spent(s) {}
    };

    int rc;

    //prep key variables
    string sql;
    string timeStr = to_string(timeFrame);
    sqlite3_stmt* stmt;

    //create address stats table if it does not exist
    if (startHeight == 1) {
        executeSQLStatement(
                "CREATE TABLE StatsAddress_" + timeStr + " ( end_time INTEGER NOT NULL, total INTEGER, Count_Over_0 INTEGER, Count_Over_1 INTEGER, Count_Over_1k INTEGER, Count_Over_1m INTEGER, num_addresses_with_assets INTEGER, num_addresses_created INTEGER, num_addresses_used INTEGER, num_quantum_unsafe INTEGER, PRIMARY KEY(end_time));",
                exceptionFailedToCreateTable());
        executeSQLStatement(
                "CREATE TABLE StatsAddressSum_" + timeStr + " ( address TEXT NOT NULL, digibyte INTEGER NOT NULL, assets INTEGER NOT NULL, spent BOOL NOT NULL, PRIMARY KEY (address) );",
                exceptionFailedToCreateTable());
    }

    //get list of all addresses that have changed since previous time frame
    vector<Change> changes;
    {
        LockedStatement addressChanges{_stmtGetAddressChangesDuringPeriod};
        addressChanges.bindInt(1, startHeight);
        addressChanges.bindInt(2, endHeight);
        addressChanges.bindInt(3, startHeight);
        addressChanges.bindInt(4, endHeight);

        addressChanges.bindInt(5, startHeight);
        addressChanges.bindInt(6, endHeight);
        addressChanges.bindInt(7, startHeight);
        addressChanges.bindInt(8, endHeight);

        addressChanges.bindInt(9, startHeight);
        addressChanges.bindInt(10, endHeight);

        addressChanges.bindInt(11, startHeight);
        addressChanges.bindInt(12, endHeight);
        addressChanges.bindInt(13, startHeight);
        addressChanges.bindInt(14, endHeight);

        while (addressChanges.executeStep() == SQLITE_ROW) {
            changes.emplace_back(
                    addressChanges.getColumnText(0),
                    addressChanges.getColumnInt64(1),
                    addressChanges.getColumnInt64(2),
                    static_cast<bool>(addressChanges.getColumnInt(3)));
        }
    }



    //get number of addresses used
    unsigned int addressesUsed = count_if(changes.begin(), changes.end(), [](const Change& ch) { return ch.spent; });

    //get number of addresses there were
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE 1";
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int previousAddressCount = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //combine the changes with the previous address sums
    sql = "INSERT INTO StatsAddressSum_" + timeStr + " (address, digibyte, assets, spent)\n"
                                                     "VALUES (?, ?, ?, ?)\n"
                                                     "ON CONFLICT(address) DO UPDATE SET\n"
                                                     "    digibyte = digibyte + (excluded.digibyte),\n"
                                                     "    assets = assets + (excluded.assets),\n"
                                                     "    spent = MAX(spent, excluded.spent);";
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    for (auto change: changes) {
        sqlite3_bind_text(stmt, 1, change.address.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, change.digibyteChange);
        sqlite3_bind_int64(stmt, 3, change.assetChange);
        sqlite3_bind_int(stmt, 4, change.spent);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            throw exceptionFailedUpdate();
        }
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);

    //get total number of addresses
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE 1";
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int addressesTotal = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get number of addresses created
    unsigned int addressesCreated = addressesTotal - previousAddressCount;

    //get number of quantum unsafe
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE spent=1 AND digibyte>0"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int quantumUnsafeAddresses = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get number of addresses with assets
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE assets>0"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int addressesWithAssets = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get funded addresses over 0
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE digibyte>0"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int fundedAddressesOver0 = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get funded addresses with at least 1 digibyte
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE digibyte>=100000000"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int fundedAddressesOver1 = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get funded addresses with at least 1k digibyte
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE digibyte>=100000000000"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int fundedAddressesOver1k = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //get funded addresses with at least 1m digibyte
    sql = "SELECT COUNT(*) FROM StatsAddressSum_" + timeStr + " WHERE digibyte>=100000000000000"; //assets must be 0 if digibyte is 0 since it takes 600 to store an asset so don't need to check asset count
    rc = sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw exceptionFailedSelect();
    }
    unsigned int fundedAddressesOver1m = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    //insert row based on calculated values
    executeSQLStatement(
            "INSERT INTO StatsAddress_" + timeStr + " (end_time, total, Count_Over_0, Count_Over_1, Count_Over_1k, Count_Over_1m, num_addresses_with_assets, num_addresses_created, num_addresses_used, num_quantum_unsafe) "
                                                    "VALUES (" +
                    to_string(endTime) + ", " + to_string(addressesTotal) + ", " + to_string(fundedAddressesOver0) + ", " + to_string(fundedAddressesOver1) + ", " + to_string(fundedAddressesOver1k) + ", " + to_string(fundedAddressesOver1m) + ", " + to_string(addressesWithAssets) + ", " + to_string(addressesCreated) + ", " + to_string(addressesUsed) + ", " + to_string(quantumUnsafeAddresses) + ");",
            exceptionFailedInsert());
}

/**
 * Returns per-algo block statistics for windows whose end_time falls in
 * [start,end]. Brings stats up to date first (updateStats).
 * @param start
 * @param end
 * @param timeFrame - stat window size; selects the StatsAlgo_<timeFrame> table
 * @return
 * Possible Errors:
 *  exceptionDataPruned if algo stats are not available
 */
std::vector<AlgoStats> Database::getAlgoStats(unsigned int start, unsigned int end, unsigned int timeFrame) {
    //make sure stats are upto date
    if (!canGetAlgoStats()) throw exceptionDataPruned();
    updateStats(timeFrame);

    //construct statement to get needed data
    std::vector<AlgoStats> algoStatsList;
    sqlite3_stmt* stmt;
    std::string sql = "SELECT * FROM StatsAlgo_" + std::to_string(timeFrame) + " WHERE end_time >= ? AND end_time <= ? ORDER BY end_time ASC, algo ASC";
    if (sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw exceptionCreatingStatement();
    }
    sqlite3_bind_int(stmt, 1, start);
    sqlite3_bind_int64(stmt, 2, end);

    //get all needed data
    while (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        AlgoStats algoStats;
        algoStats.time = sqlite3_column_int(stmt, 0);
        algoStats.algo = sqlite3_column_int(stmt, 1);
        algoStats.blocks = sqlite3_column_int(stmt, 5);
        algoStats.difficultyMin = sqlite3_column_double(stmt, 2);
        algoStats.difficultyMax = sqlite3_column_double(stmt, 3);
        algoStats.difficultyAvg = sqlite3_column_double(stmt, 4);
        algoStatsList.push_back(algoStats);
    }

    //finalize and return
    sqlite3_finalize(stmt);
    return algoStatsList;
}

/**
 * Returns per-window address statistics for windows whose end_time falls in
 * [start,end]. Brings stats up to date first (updateStats).
 * @param start
 * @param end
 * @param timeFrame - stat window size; selects the StatsAddress_<timeFrame> table
 * @return
 * Possible Errors:
 *  exceptionDataPruned if address stats are not available
 */
std::vector<AddressStats> Database::getAddressStats(unsigned int start, unsigned int end, unsigned int timeFrame) {
    //make sure stats are upto date
    if (!canGetAddressStats()) throw exceptionDataPruned();
    updateStats(timeFrame);

    //construct statement to get needed data
    std::vector<AddressStats> addressStatsList;
    sqlite3_stmt* stmt;
    std::string sql = "SELECT * FROM StatsAddress_" + std::to_string(timeFrame) + " WHERE end_time >= ? AND end_time <= ? ORDER BY end_time ASC";
    if (sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw exceptionCreatingStatement();
    }
    sqlite3_bind_int(stmt, 1, start);
    sqlite3_bind_int64(stmt, 2, end);

    //get all needed data
    while (executeSqliteStepWithRetry(stmt) == SQLITE_ROW) {
        AddressStats addressStats;
        addressStats.time = sqlite3_column_int(stmt, 0);
        addressStats.created = sqlite3_column_int(stmt, 7);
        addressStats.used = sqlite3_column_int(stmt, 8);
        addressStats.withAssets = sqlite3_column_int(stmt, 6);
        addressStats.over0 = sqlite3_column_int(stmt, 2);
        addressStats.over1 = sqlite3_column_int(stmt, 3);
        addressStats.over1k = sqlite3_column_int(stmt, 4);
        addressStats.over1m = sqlite3_column_int(stmt, 5);
        addressStats.quantumInsecure = sqlite3_column_int(stmt, 9);
        addressStats.total = sqlite3_column_int(stmt, 1);
        addressStatsList.push_back(addressStats);
    }

    //finalize and return
    sqlite3_finalize(stmt);
    return addressStatsList;
}

/**
 * Add an op_return that is unknown how to process to database
 * @param txid
 * @param data
 */
void Database::addUnknown(const std::string& txid, const Blob& data) {
    Blob txidBlob(txid);
    LockedStatement stmt{_stmtInsertUnknown};
    stmt.bindBlob(1, txidBlob);
    stmt.bindBlob(2, data);
    if (stmt.executeStep() != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
}

/**
 * Calls a callback for each unknown 1 at a time.  If the callback returns true it will be deleted from the unknown list
 * @param callback
 */
void Database::checkUnknown(const std::function<bool(const std::string&, const Blob&)>& callback) {
    vector<Blob> txidsToDelete;

    //get list of values that should be deleted
    {
        LockedStatement getStmt{_stmtGetUnknowns};
        while (getStmt.executeStep() == SQLITE_ROW) {
            Blob txid = getStmt.getColumnBlob(0);
            Blob data = getStmt.getColumnBlob(1);
            bool shouldDelete = callback(txid.toHex(), data); //let callback process request
            if (shouldDelete) txidsToDelete.push_back(txid);
        }
    }

    //delete values that are now known
    LockedStatement deleteStmt{_stmtDeleteFromUnknowns};
    for (const Blob& txid: txidsToDelete) {
        deleteStmt.bindBlob(1, txid);
        deleteStmt.executeStep();
        deleteStmt.reset();
    }
}

/**
 * Inserts an encrypted key to the database
 * @param address
 * @param data
 */
void Database::addEncryptedKey(const std::string& address, const Blob& data) {
    LockedStatement stmt{_stmtInsertEncryptedKey};
    stmt.bindText(1, address);
    stmt.bindBlob(2, data);
    if (stmt.executeStep() != SQLITE_DONE) {
        std::string sqlErr = sqlite3_errmsg(_db);
        handleSpecialErrors(__LINE__);
        throw exceptionFailedInsert(__LINE__, sqlErr);
    }
}

/**
 * Gets an encrypted key
 * @param address
 * @return
 */
Blob Database::getEncryptedKey(const std::string& address) {
    LockedStatement stmt{_stmtGetEncryptedKey};
    stmt.bindText(1, address);
    if (stmt.executeStep() != SQLITE_ROW) throw exceptionFailedSelect();
    return stmt.getColumnBlob(0);
}

/**
* Helper function to allow retying a command if database busy
* @param stmt
* @param maxRetries
* @param sleepDurationMs
* @return
*/
int Database::executeSqliteStepWithRetry(sqlite3_stmt* stmt, int maxRetries, int sleepDurationMs) {
    int rc;
    for (int i = 0; i < maxRetries; ++i) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE || rc == SQLITE_OK || rc == SQLITE_ROW) {
            return rc; // Successfully executed
        } else if (rc == SQLITE_LOCKED || rc == SQLITE_BUSY) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepDurationMs)); // Sleep before retrying
        } else {
            return rc; // Some other error occurred, return the error code
        }
    }
    return rc; // Return the last error code if maxRetries reached
}

/**
 * Prepares, steps (with busy-retry), and finalizes a one-off SQL statement that
 * returns no rows. Throws exceptionCreatingStatement if preparation fails, or a
 * copy of errorToThrowOnFail if the step does not return SQLITE_DONE.
 * @param query
 * @param errorToThrowOnFail - exception thrown when the statement fails to run
 */
void Database::executeSQLStatement(const string& query, const std::exception& errorToThrowOnFail) {
    int rc;
    sqlite3_stmt* stmt;
    rc = sqlite3_prepare_v2(_db, query.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        handleSpecialErrors(__LINE__);
        sqlite3_finalize(stmt);
        throw exceptionCreatingStatement();
    }
    rc = executeSqliteStepWithRetry(stmt);
    if (rc != SQLITE_DONE) {
        handleSpecialErrors(__LINE__);
        sqlite3_finalize(stmt);
        throw errorToThrowOnFail;
    }
    sqlite3_finalize(stmt);
}

/**
 * Helper function that handles special errors
 * If errors are not expected call using  handleSpecialErrors(__LINE__)
 * If errors are expected call using handleSpecialErrors()
 */
void Database::handleSpecialErrors(unsigned int lineNumber) {
    string tempErrorMessage = sqlite3_errmsg(_db);
    /*
    if (tempErrorMessage == "no more rows available") {
        Log::GetInstance()->addMessage("Known Unrecoverable Database Error: " + tempErrorMessage, Log::CRITICAL);
        std::abort();                                  //crash the program
        throw runtime_error("no more rows available"); //backup in case above does not work
    }
     */
    if (lineNumber != 0) {
        //WARNING, not DEBUG. This only ever runs on a path that is about to throw, so it cannot
        //spam - and the generic "Database Exception: Update failed" that reaches the operator
        //names neither the statement nor the SQLite cause. At DEBUG it was invisible under the
        //default logscreen=10/logfile=20, which left a real CRITICAL seen in the field with no
        //way to identify the throw site short of reproducing it. Now the line number and SQLite
        //message land in the normal log immediately above the exception.
        Log::GetInstance()->addMessage("Error thrown in database.cpp on line " + to_string(lineNumber) + ": " + tempErrorMessage, Log::WARNING);
    }
}

/**
 * Checks if index exists.
 * Not prepared because this gets executed during the preparation cycle
 * @param indexName
 * @return
 */
bool Database::indexExists(const string& indexName) {
    std::string sql = "SELECT name FROM sqlite_master WHERE type='index' AND name=?";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare statement: " << sqlite3_errmsg(_db) << std::endl;
        throw Database::exceptionCreatingStatement();
    }

    sqlite3_bind_text(stmt, 1, indexName.c_str(), -1, SQLITE_TRANSIENT);

    bool exists = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        exists = true; // Index exists
    }

    sqlite3_finalize(stmt);
    return exists;
}
/**
 * Creates one queued performance index (from addPerformanceIndex). Pops indexes
 * off the pending list, skipping any that already exist, and creates the next
 * real one, setting state to ChainAnalyzer::BUSY while doing so. If creation
 * fails the index is pushed back to be retried later. Call repeatedly to drain
 * the queue.
 * @param state - chain-analyzer state flag set to BUSY during index creation
 */
void Database::executePerformanceIndex(std::atomic<int>& state) {
    //find an index that needs adding or exit if none to add
    PerformanceIndex index;
    do {
        if (_performanceIndexes.empty()) return; //check if we have emptied the array
        state = ChainAnalyzer::BUSY;
        index = _performanceIndexes.back(); //get last element
        _performanceIndexes.pop_back();     //remove it
    } while (indexExists(index.name));

    //add the index
    Log* log = Log::GetInstance();
    log->addMessage("Creating performance index " + index.name);
    int rc = sqlite3_exec(_db, index.command.c_str(), nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK) {
        _performanceIndexes.emplace_back(index); //couldn't execute so push it back on to be done later
    }
    log->addMessage("Finished creating performance index " + index.name);
}
