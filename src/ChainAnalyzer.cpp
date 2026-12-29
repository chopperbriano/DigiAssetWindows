//
// Created by mctrivia on 02/02/23.
//
// ChainAnalyzer implementation — the node's chain-indexing worker.
//
// Contains the sync loop (phaseSync), the fork-recovery logic (phaseRewind),
// the pruning logic (phasePrune), per-transaction processing (processTX), and
// the config load/save that persists prune/storage preferences to config.cfg.
// Runs on the Threaded worker thread; on any thrown exception mainFunction()
// is re-entered so a bad block is retried with backoff before giving up.
//

#include "ChainAnalyzer.h"
#include "DSAsset/Api.h"
#include "DSAsset/NetworkProfile.h"
#include "EventBroadcaster.h"
#include "AppMain.h"
#include "BitIO.h"
#include "Config.h"
#include "Database.h"
#include "DigiAsset.h"
#include "DigiAssetConstants.h"
#include "DigiDollar.h"
#include "DigiByteCore.h"
#include "DigiByteTransaction.h"
#include "KYC.h"
#include "Log.h"
#include "PermanentStoragePool/PermanentStoragePoolList.h"
#include "utils.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <thread>
#include <typeinfo>

using namespace std;

namespace {
    //never equal to a block hash: forces phaseRewind to walk back (P03-D02, P03-D04)
    const std::string SHORTER_CHAIN_SENTINEL = "core-active-chain-shorter-than-index";
} // namespace


std::map<std::string, int> ChainAnalyzer::_pinAssetExtraMimeTypes;

/*
 ██████╗ ██████╗ ███╗   ██╗███████╗████████╗██████╗ ██╗   ██╗ ██████╗████████╗ ██████╗ ██████╗
██╔════╝██╔═══██╗████╗  ██║██╔════╝╚══██╔══╝██╔══██╗██║   ██║██╔════╝╚══██╔══╝██╔═══██╗██╔══██╗
██║     ██║   ██║██╔██╗ ██║███████╗   ██║   ██████╔╝██║   ██║██║        ██║   ██║   ██║██████╔╝
██║     ██║   ██║██║╚██╗██║╚════██║   ██║   ██╔══██╗██║   ██║██║        ██║   ██║   ██║██╔══██╗
╚██████╗╚██████╔╝██║ ╚████║███████║   ██║   ██║  ██║╚██████╔╝╚██████╗   ██║   ╚██████╔╝██║  ██║
 ╚═════╝ ╚═════╝ ╚═╝  ╚═══╝╚══════╝   ╚═╝   ╚═╝  ╚═╝ ╚═════╝  ╚═════╝   ╚═╝    ╚═════╝ ╚═╝  ╚═╝
 */

ChainAnalyzer::ChainAnalyzer() {
    //reset config variables
    resetConfig();
}

ChainAnalyzer::~ChainAnalyzer() {
    stop();
    watchdogStop(); //shutdownFunction does this on the normal path; belt and braces for the rest
}

/*
 ██████╗ ██████╗ ███╗   ██╗███████╗██╗ ██████╗
██╔════╝██╔═══██╗████╗  ██║██╔════╝██║██╔════╝
██║     ██║   ██║██╔██╗ ██║█████╗  ██║██║  ███╗
██║     ██║   ██║██║╚██╗██║██╔══╝  ██║██║   ██║
╚██████╗╚██████╔╝██║ ╚████║██║     ██║╚██████╔╝
 ╚═════╝ ╚═════╝ ╚═╝  ╚═══╝╚═╝     ╚═╝ ╚═════╝
 */

/**
 * Stops the worker (if running) and restores every state and config variable to
 * its built-in default. Called by the constructor and whenever the config file
 * changes. Note the meta-data pin settings are static and not reset here.
 */
void ChainAnalyzer::resetConfig() {
    stop();

    //default state values
    _height = 1;
    _nextHash = "";

    //default config values(chain data)
    _pruneAge = 5760; //number of blocks to keep for roll back protection(-1 don't prune, default is 1 day)
    _pruneInterval = (int) ceil(_pruneAge / PRUNE_INTERVAL_DIVISOR / 100) * 100;
    _pruneExchangeHistory = true;
    _pruneUTXOHistory = true;
    _pruneVoteHistory = true;
    _verifyDatabaseWrite = true;
    _showAllBlockSyncTime = false;
    _trackDigiDollar = true;
    _rangeOverflowRepairFrom = static_cast<int>(DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT);
}

/**
 * Changes what config file we should use
 * @param fileName
 */
void ChainAnalyzer::setFileName(const std::string& fileName) {
    //make change
    _configFileName = fileName;

    //make sure chain analyzer is shut down and reset
    resetConfig();

    //if file exists load it
    try {
        loadConfig();
    } catch (const Config::exceptionConfigFileMissing& e) {
        //no config file so just ignore
    }
}

/**
 * Reads the config file named by _configFileName and applies every persisted
 * chain-data setting (prune ages/flags, storage flags, verify/verbose flags)
 * into this object via the setters. Throws Config::exceptionConfigFileMissing
 * if the file does not exist (caught by setFileName).
 */
void ChainAnalyzer::loadConfig() {
    Config config = Config(_configFileName);

    //load values in to class(chain data)
    setPruneAge(config.getInteger("pruneage", 5760)); //-1 for don't prune, default daily
    setPruneExchangeHistory(config.getBool("pruneexchangehistory", true));
    setPruneUTXOHistory(config.getBool("pruneutxohistory", true));
    setPruneVoteHistory(config.getBool("prunevotehistory", true));
    setStoreNonAssetUTXO(config.getBool("storenonassetutxo", false));
    setTrackDigiDollar(config.getBool("trackdigidollar", true));
    _rangeOverflowRepairFrom = config.getInteger("rangeoverflowrepairfrom",
                                                 static_cast<int>(DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT));
    _verifyDatabaseWrite = config.getBool("verifydatabasewrite", true);
    _showAllBlockSyncTime = config.getBool("showallblocksynctimes", false);
    // Opt-in: overlap block fetch (RPC) with block processing (DB) during deep
    // bulk sync via a background prefetch thread. Default off (serial) - flip to
    // benchmark. Only engages when >110 blocks behind, in the asset era.
    _pipelineSync = config.getBool("pipelinesync", false);
}

/**
 * This function is used for testing purposes.  It allows creating the object without starting but still having realistic values
 * @param databaseHeight
 * @param syncLevel
 */
void ChainAnalyzer::loadFake(unsigned int databaseHeight, int syncLevel) {
    _height = databaseHeight;
    _state = syncLevel;
}

/**
 * Writes the current prune/storage settings plus the static extra-pin MIME-type
 * map back to the config file, preserving any comments/ordering already present
 * (see Config::write). Overwrites _configFileName in place.
 */
void ChainAnalyzer::saveConfig() {
    Config config = Config(_configFileName);
    config.setInteger("pruneage", _pruneAge);
    config.setBool("pruneexchangehistory", _pruneExchangeHistory);
    config.setBool("pruneutxohistory", _pruneUTXOHistory);
    config.setBool("prunevotehistory", _pruneVoteHistory);
    config.setBool("storenonassetutxo", _storeNonAssetUTXOs);
    config.setBool("trackdigidollar", _trackDigiDollar);
    config.setIntegerMap("pinassetextra", _pinAssetExtraMimeTypes);
    config.write();
}


int ChainAnalyzer::getPruneAge() const {
    return _pruneAge;
}

bool ChainAnalyzer::shouldPruneExchangeHistory() const {
    return _pruneExchangeHistory;
}

/**
 * Enables/disables pruning of exchange-rate history. Refuses (throws
 * exceptionAlreadyPruned) to turn pruning OFF if the DB has already pruned this
 * data, because the removed history cannot be recovered without a full resync.
 */
void ChainAnalyzer::setPruneExchangeHistory(bool shouldPrune) {
    Database* db = AppMain::GetInstance()->getDatabase();
    if (!shouldPrune && (db->getBeenPrunedExchangeHistory() >= 0)) throw exceptionAlreadyPruned();
    _pruneExchangeHistory = shouldPrune;
}

bool ChainAnalyzer::shouldPruneUTXOHistory() const {
    return _pruneUTXOHistory;
}

/**
 * Enables/disables pruning of spent-UTXO history. Throws exceptionAlreadyPruned
 * if asked to disable pruning after the DB has already pruned this data.
 */
void ChainAnalyzer::setPruneUTXOHistory(bool shouldPrune) {
    Database* db = AppMain::GetInstance()->getDatabase();
    if (!shouldPrune && (db->getBeenPrunedUTXOHistory() >= 0)) throw exceptionAlreadyPruned();
    _pruneUTXOHistory = shouldPrune;
}

bool ChainAnalyzer::shouldPruneVoteHistory() const {
    return _pruneVoteHistory;
}

/**
 * Enables/disables pruning of vote history. Throws exceptionAlreadyPruned if
 * asked to disable pruning after the DB has already pruned this data.
 */
void ChainAnalyzer::setPruneVoteHistory(bool shouldPrune) {
    Database* db = AppMain::GetInstance()->getDatabase();
    if (!shouldPrune && (db->getBeenPrunedVoteHistory() >= 0)) throw exceptionAlreadyPruned();
    _pruneVoteHistory = shouldPrune;
}

bool ChainAnalyzer::shouldStoreNonAssetUTXO() const {
    return _storeNonAssetUTXOs;
}

/**
 * Sets whether UTXOs that carry no DigiAsset data should still be stored. Throws
 * exceptionAlreadyPruned if asked to START storing them after the DB has already
 * been told to discard them (they'd be missing for past blocks).
 */
void ChainAnalyzer::setStoreNonAssetUTXO(bool shouldStore) {
    Database* db = AppMain::GetInstance()->getDatabase();
    if (shouldStore && (db->getBeenPrunedNonAssetUTXOHistory())) throw exceptionAlreadyPruned();
    _storeNonAssetUTXOs = shouldStore;
}

bool ChainAnalyzer::shouldTrackDigiDollar() const {
    return _trackDigiDollar;
}

void ChainAnalyzer::setTrackDigiDollar(bool shouldTrack) {
    //Turning tracking off leaves a hole in the DigiDollar history that later blocks cannot fill,
    //so clear the sync marker.  Turning it back on then triggers a full backfill rather than
    //silently serving balances that are missing everything from the gap.
    if (!shouldTrack && _trackDigiDollar) {
        AppMain::GetInstance()->getDatabase()->setDigiDollarSyncHeight(0);
    }
    _trackDigiDollar = shouldTrack;
}

/**
 * returns 0 if we should not prune right now otherwise returns height we can prune up to
 * @param height
 * @return
 */
unsigned int ChainAnalyzer::pruneMax(unsigned int height) {
    if (_pruneAge < 0) return 0;                //no pruning
    if (height % _pruneInterval != 0) return 0; //not time to prune
    if (height <= (unsigned) _pruneAge) return 0; //below the prune window - unsigned, so the old (height-_pruneAge<0) was dead code (audit low)
    return height - (unsigned) _pruneAge;
}

/**
 * Sets how many recent blocks of history to retain (-1 disables pruning) and
 * recomputes _pruneInterval — how often pruning runs — as a multiple of 100
 * blocks derived from the age and PRUNE_INTERVAL_DIVISOR.
 */
void ChainAnalyzer::setPruneAge(int age) {
    _pruneAge = age;
    _pruneInterval = (int) ceil(1.0 * _pruneAge / PRUNE_INTERVAL_DIVISOR / 100) *
                     100; //make sure prune interval is multiple of 100
}


/*
██╗      ██████╗  ██████╗ ██████╗
██║     ██╔═══██╗██╔═══██╗██╔══██╗
██║     ██║   ██║██║   ██║██████╔╝
██║     ██║   ██║██║   ██║██╔═══╝
███████╗╚██████╔╝╚██████╔╝██║
╚══════╝ ╚═════╝  ╚═════╝ ╚═╝
 */

/**
 * Threaded startup hook, run once when the worker thread launches. Marks state
 * INITIALIZING, reads the last stored block height from the DB, clears any
 * partially-processed block above it (crash recovery), and records whether
 * non-asset UTXOs are being stored so the DB behaves consistently.
 */
void ChainAnalyzer::startupFunction() {
    Log* log = Log::GetInstance();

    //mark as initializing
    _state = INITIALIZING;
    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();

    //find block we left off at
    _height = db->getBlockHeight();

    // Core answered once during boot, but that does NOT mean it can serve this call
    // yet: it may still be warming up, or be behind our stored height after its own
    // reindex/rewind, and getblockhash then throws.  Wait it out here rather than
    // letting the throw escape - waiting is always right for a local node that is
    // coming up, and this keeps the common case out of the log entirely.
    if (!waitForCoreHeight(_height)) return; //stop requested while waiting

    //make sure everything is set up.
    // Always use the fast/relaxed-durability pragmas for the genesis->tip
    // catch-up: chain.db is fully re-derivable from the blockchain, so a crash
    // mid-sync just means re-syncing - and this is the single biggest
    // initial-sync speedup (avoids an fsync per block + gives a 256MB cache).
    // If the operator asked for durable writes (verifydatabasewrite=true, the
    // default), they're restored once we reach the tip in phaseSync().
    // Deliberately AFTER the wait above so a node that never gets past startup is
    // not left sitting in relaxed-durability mode with no sync running.
    db->disableWriteVerification();
    _writeVerificationRestored = false;

    //P031-D01: the hash the index stored for _height, not Core's.  Taking Core's hash here meant a
    //reorganisation of exactly this block while DigiAssetWindows was stopped was never seen: the
    //block's data was re-read from Core's new block but its header row kept the abandoned hash.
    //phaseRewind compares the two and walks back like any other fork.
    _nextHash = resumeHash(_height);

    //clear the block we left off on just in case it was partially processed
    log->addMessage("Repairing database from shutdown");
    db->clearBlocksAboveHeight(_height);
    log->addMessage("Repair complete");

    //make sure database knows if we want to store non asset utxos
    if (!shouldStoreNonAssetUTXO()) {
        //mark as has been pruned if we aren't keeping and database will not store them
        db->setBeenPrunedNonAssetUTXOHistory(true);
    }

    //start watching for steps that never finish
    watchdogStart();

    //remember the newest oracle epoch so the sync loop can skip re-reading commitments it has
    _lastOracleEpoch = db->getDigiDollarLastEpoch();

    //rewind far enough to index the DigiDollar era if we have never done it
    phaseDigiDollarBackfill();

    //re-read the blocks this node decoded before the range-transfer overflow fix, once
    phaseRangeOverflowRepair();
}

/**
 * Blocks until DigiByte Core is answering RPC and has at least `height` blocks.
 *
 * Every non-auth RPC failure reaches us as exceptionCoreOffline, so a node that is
 * merely mid-warmup is indistinguishable from one that is genuinely down - and both
 * used to escape startupFunction() and kill this thread permanently.  A local node
 * that is starting will always finish starting, so waiting is the correct response;
 * the caller only gives up if the operator asks to shut down.
 *
 * Logs once when it starts waiting and once when the wait clears, so a slow Core
 * start is visible without the log filling up while we poll.
 *
 * @param height block height Core must be able to serve
 * @return true once Core is ready, false if stop() was requested while waiting
 */
bool ChainAnalyzer::waitForCoreHeight(int height) {
    Log* log = Log::GetInstance();
    DigiByteCore* dgb = AppMain::GetInstance()->getDigiByteCore();

    bool announced = false;
    while (!stopRequested()) {
        std::string reason;
        try {
            if (static_cast<long long>(dgb->getBlockCount()) >= static_cast<long long>(height)) {
                if (announced) {
                    log->addMessage("DigiByte Core is ready - starting chain analysis at block " +
                                    to_string(height) + ".");
                }
                return true;
            }
            reason = "it has not reached block " + to_string(height) + " yet";
        } catch (const std::exception& e) {
            reason = e.what();
        }

        if (!announced) {
            announced = true;
            log->addMessage("Waiting for DigiByte Core before chain analysis can start (" + reason +
                                    ").  This is normal while the node finishes starting up.",
                            Log::WARNING);
        }

        //poll in slices so a shutdown request is honoured promptly
        for (int waited = 0; (waited < 5000) && !stopRequested(); waited += 100) {
            this_thread::sleep_for(chrono::milliseconds(100));
        }
    }
    return false;
}

/**
 * DigiDollar activated at block 23,869,440, which is below where most existing nodes are already
 * synced to.  Balances and vaults can only be reconstructed by replaying those blocks, so on the
 * first run after upgrading we rewind to just below activation and let the normal sync path redo
 * that range.  clearBlocksAboveHeight() removes the stale rows on the way down, so the replay is
 * additive rather than duplicating anything.
 *
 * The marker is only set once, after the rewind is scheduled.  From then on ordinary reorg
 * handling keeps the DigiDollar tables consistent, so this never runs again unless the operator
 * turns tracking off and back on.
 */
void ChainAnalyzer::phaseDigiDollarBackfill() {
    if (!shouldTrackDigiDollar()) return;

    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();
    Log* log = Log::GetInstance();

    const unsigned int activation = DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT;

    //nothing to backfill until the chain we have indexed actually reaches DigiDollar
    if (static_cast<unsigned int>(_height) < activation) return;

    //already indexed
    if (db->getDigiDollarSyncHeight() >= activation) return;

    //A node that prunes UTXO history below the activation height cannot be rewound that far.
    //Say so plainly rather than starting a rewind that will restart the whole sync.
    int prunedTo = db->getBeenPrunedUTXOHistory();
    if ((prunedTo >= 0) && (static_cast<unsigned int>(prunedTo) >= activation)) {
        log->addMessage(
                "DigiDollar history cannot be indexed: UTXO history is pruned to " + to_string(prunedTo) +
                        ", above the DigiDollar activation height " + to_string(activation) +
                        ".  Resync from scratch or set trackdigidollar=0 to silence this.",
                Log::CRITICAL);
        return;
    }

    log->addMessage("DigiDollar indexing has not been run.  Rewinding from " + to_string(_height) +
                            " to " + to_string(activation - 1) + " to index it - this will take a while.",
                    Log::WARNING);

    //a failed clear was rolled back: stay where we are and try again on the next start, unmarked
    if (!db->clearBlocksAboveHeight(static_cast<int>(activation) - 1)) {
        log->addMessage("DigiDollar rewind failed and was rolled back; it will be retried on the next start.",
                        Log::CRITICAL);
        return;
    }
    _height = static_cast<int>(activation) - 1;
    _nextHash = db->getBlockHash(_height);
    _lastOracleEpoch = 0;

    //Mark it done now rather than at the end of the replay.  The rewind has already discarded
    //everything above this height, so an interruption leaves the normal sync path to finish the
    //job - re-running the rewind on the next start would throw away good work.
    db->setDigiDollarSyncHeight(activation);
}

/**
 * Range-transfer overflow repair (23 Dec 2026).  Blocks decoded before the fix in
 * DigiByteTransaction::decodeAssetTransfer may hold asset units a wrapped range transfer created from nothing
 * (see DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT).  On the first run after upgrading, a node that has
 * indexed past the repair height rewinds to just below it and the normal sync path re-reads those blocks with
 * the fix, the same way phaseDigiDollarBackfill replays the DigiDollar era.
 *
 * A node whose UTXO history is pruned above the repair height cannot rewind that far (the spent outputs the
 * re-read needs are gone).  It is told so plainly, every start, and keeps running on its current records: the
 * operator chooses a full resync (or a snapshot made with the fix).  Nothing is rewound half way.
 *
 * The marker records the height the repair ran from, so lowering rangeoverflowrepairfrom runs it again.
 */
void ChainAnalyzer::phaseRangeOverflowRepair() {
    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();
    Log* log = Log::GetInstance();

    if (_rangeOverflowRepairFrom <= 0) { //rangeoverflowrepairfrom=0 turns the repair off
        _rangeRepairState = RANGE_REPAIR_OFF;
        return;
    }
    const int from = _rangeOverflowRepairFrom;
    const int done = db->getRangeOverflowRepairFrom();
    if ((done > 0) && (done <= from)) { //already re-read from this height or lower
        _rangeRepairState = RANGE_REPAIR_DONE;
        return;
    }

    //never indexed that far: every block above it will be decoded with the fix anyway
    if (_height < from) {
        db->setRangeOverflowRepairFrom(from);
        _rangeRepairState = RANGE_REPAIR_DONE;
        return;
    }

    //The re-read needs everything a rewind restores: spent UTXOs (un-spent by the clear), and the vote and
    //exchange-rate rows the transfers above the repair height were checked against.  If any of those is pruned
    //above it, rewinding would lose data for good, so nothing is rewound.
    int prunedTo = db->getBeenPrunedUTXOHistory();
    string pruned;
    if ((prunedTo >= 0) && (prunedTo >= from)) pruned = "UTXO history is pruned to " + to_string(prunedTo);
    int votesPrunedTo = db->getBeenPrunedVoteHistory();
    if (pruned.empty() && (votesPrunedTo >= 0) && (votesPrunedTo >= from - 1)) {
        pruned = "vote history is pruned to " + to_string(votesPrunedTo);
    }
    int ratesPrunedTo = db->getBeenPrunedExchangeHistory();
    if (pruned.empty() && (ratesPrunedTo >= 0) &&
        (ratesPrunedTo >= from - static_cast<int>(DigiAsset::EXCHANGE_RATE_LENIENCY))) {
        pruned = "exchange-rate history is pruned to " + to_string(ratesPrunedTo);
    }
    if (!pruned.empty()) {
        log->addMessage(
                "Asset records may include units created by the range-transfer overflow (fixed in this version) at "
                "or above block " + to_string(from) + ", but " + pruned +
                        ", so those blocks cannot be re-read here.  Resync from scratch (or restore a snapshot made "
                        "with this version) to correct them.  Set rangeoverflowrepairfrom=0 to silence this.",
                Log::CRITICAL);
        _rangeRepairState = RANGE_REPAIR_NEEDS_RESYNC;
        return;
    }

    log->addMessage("Re-reading blocks from " + to_string(from) + " to " + to_string(_height) +
                            " with the range-transfer overflow fix.  This removes asset units that were never "
                            "really transferred and takes a while.",
                    Log::WARNING);

    //a failed clear was rolled back: stay where we are and try again on the next start, unmarked
    if (!db->clearBlocksAboveHeight(from - 1)) {
        log->addMessage("Range-transfer overflow repair: the rewind failed and was rolled back; it will be retried "
                        "on the next start.",
                        Log::CRITICAL);
        _rangeRepairState = RANGE_REPAIR_RETRYING;
        return;
    }
    _height = from - 1;
    _nextHash = db->getBlockHash(_height);
    _lastOracleEpoch = 0;

    //Marked now, as phaseDigiDollarBackfill does: the rewind has already discarded everything above, so an
    //interruption leaves the normal sync path to finish the replay.
    db->setRangeOverflowRepairFrom(from);
    _rangeRepairState = RANGE_REPAIR_DONE; //the normal sync path now re-reads the blocks above
}

/**
 * Threaded main hook — the body of the sync loop. On the first call it runs
 * straight through; on any later call (meaning a previous run threw) it first
 * re-reads height from the DB, rolls back the failed block, and applies an
 * error-count backoff: sleep after 3 consecutive failures, and after 10 give up
 * (set STOPPED and idle until stop is requested). On success it runs phaseRewind
 * then phaseSync and resets the error count; on exception it logs and re-throws
 * so the Threaded framework re-enters this function to retry.
 */
void ChainAnalyzer::mainFunction() {
    Log* log = Log::GetInstance();

    // The ENTIRE body runs under one try/catch so we capture the real cause no
    // matter which step threw. Previously only phaseRewind/phaseSync were wrapped,
    // so an exception from the recovery preamble below (getBlockHeight /
    // getBlockHash / clearBlocksAboveHeight - e.g. a "Database ... SQL command
    // failed") escaped WITHOUT setting _lastError/_lastErrorHeight, and the next
    // recovery line then reported the useless "block 0 ... Cause: unknown error".
    try {
        // On the first call after startupFunction(), state is already correct.
        // On subsequent calls (after an exception), re-read from DB to recover.
        if (_lastPassFailed) {
            // _errorCount exists to catch ONE block that keeps failing. But it only
            // resets after phaseSync() RETURNS, and phaseSync() does not return until
            // it reaches the chain tip - so during a long catch-up (a DigiDollar
            // backfill replays ~212,000 blocks) the reset never runs. Unrelated
            // transient RPC hiccups, minutes apart and each recovered on the first
            // try, accumulated into a fake streak that would hit the give-up at 10
            // and STOP a sync that was making perfectly good progress.
            //
            // Advancing past the previous failure proves the chain is moving, so the
            // streak is over however many hiccups came before it. Only repeated
            // failures at the SAME (or an earlier) block still count as a streak,
            // which is the poison-block case this was built for.
            if (_lastErrorHeight > _errorStreakHeight) _errorCount = 0;
            _errorStreakHeight = _lastErrorHeight;
            _errorCount++;
            AppMain* main = AppMain::GetInstance();
            Database* db = main->getDatabase();
            // Explain WHAT failed, WHY, and HOW we recovered - "Recovered from
            // error" alone tells the operator nothing. Log this BEFORE the recovery
            // DB/RPC calls so that if THOSE throw (a persistent DB/RPC fault) the
            // cause from the last failure is still surfaced, not swallowed.
            std::string cause = _lastError.empty() ? "unknown error" : _lastError;
            log->addMessage(
                "Auto-recovered from a sync error at block " + std::to_string(_lastErrorHeight) +
                " (attempt " + std::to_string(_errorCount) + "). Cause: " + cause +
                ". Action: discarding the incomplete block and re-reading the chain, then retrying." +
                " Usually a transient RPC/tip hiccup.",
                Log::WARNING);

            // Back off once the error is clearly not clearing on its own, but NEVER give
            // up permanently. This used to set STOPPED and sleep until someone restarted
            // the node, which turned a long transient fault into a dead node nobody was
            // watching - and with a 212,000-block DigiDollar replay in flight, ten
            // hiccups is not many. Upstream reached the same conclusion independently
            // (mctrivia 90f0ea6): keep retrying, just slowly, so the node recovers
            // unattended once the cause clears.
            if (_errorCount >= static_cast<int>(REPEAT_ERRORS_BEFORE_PAUSE)) {
                if (_errorCount == static_cast<int>(REPEAT_ERRORS_BEFORE_PAUSE)) {
                    //said once here rather than on every pass from now on
                    log->addMessage("Chain analyzer has failed " + std::to_string(_errorCount) +
                        " times in a row at block " + std::to_string(_lastErrorHeight) +
                        " and is not getting past it: " + cause +
                        ".  Still retrying, now every " + std::to_string(REPEAT_FAILURE_PAUSE_SECONDS) +
                        " seconds.  Please report this block + error.", Log::CRITICAL);
                }
                pause(REPEAT_FAILURE_PAUSE_SECONDS);
            } else if (_errorCount >= 3) {
                log->addMessage("  still failing at block " + std::to_string(_lastErrorHeight) +
                    " after " + std::to_string(_errorCount) + " tries - waiting 10s before the next retry.", Log::WARNING);
                pause(10);
            }

            _height = db->getBlockHeight();          // last fully-committed block (good)
            DigiByteCore* dgb = AppMain::GetInstance()->getDigiByteCore(); //P03-D02 (declaration lost in the win.165 merge)
            //P03-D02: after a reorganisation to a chain with FEWER blocks than the index, Core has
            //no block at _height and getblockhash threw here forever. phaseRewind walks it back.
            //P031-D01: otherwise the stored hash, compared with Core in phaseRewind (see startupFunction)
            if (dgb->getBlockCount() < static_cast<uint>(_height)) {
                _nextHash = SHORTER_CHAIN_SENTINEL;
            } else {
                _nextHash = resumeHash(_height);
            }
            //P031-D02: a transient Core error is not a reason to discard valid state.  The anchor is
            //written in the same transaction as a block's data, so if it names exactly the newest
            //stored block, that block is complete (the failure came while waiting at the tip or after
            //the commit): keep it and resume after it.  Otherwise the newest block is partial and is
            //discarded as before.  A real reorganisation is still found by phaseRewind, which compares
            //the stored hash (_nextHash) with Core and clears from the fork.
            unsigned int committedHeight = 0;
            std::string committedHash;
            bool committed = db->dsGetCommittedAnchor(committedHeight, committedHash) &&
                             (committedHeight == static_cast<unsigned int>(_height)) &&
                             (_nextHash != SHORTER_CHAIN_SENTINEL) && (committedHash == _nextHash);
            if (committed) {
                _resumeAfterCommitted = true;
                log->addMessage("Block " + std::to_string(_height) +
                                " is fully committed - kept; resuming after it (no data discarded)", Log::INFO);
            } else {
                _resumeAfterCommitted = false;
                db->clearBlocksAboveHeight(_height);     // discard the partially-written failed block
            }
        }
        _lastPassFailed = false;   //a pass that reaches here did not throw

        phaseRewind();
        phaseSync();
        _errorCount = 0;      // reset on success
        _lastError.clear();
    } catch (const std::exception& e) {
        // Roll back any transaction left open by the throw BEFORE re-entering, or
        // the leaked BEGIN/_transactionDepth would stop all future commits (silent
        // data loss). Safe even if none is open.
        try { AppMain::GetInstance()->getDatabase()->abortTransaction(); } catch (...) {}
        // Capture the real cause + block for the recovery line logged on re-entry.
        _lastPassFailed = true;
        _lastError = e.what();
        if (_lastError.empty()) _lastError = std::string("unlabeled exception (") + typeid(e).name() + ")";
        _lastErrorHeight = _height;   // the block we were processing when it threw (phaseSync works on _height itself; +1 named the next block)
        // Deliberately NOT re-thrown. The old code re-threw "so the Threaded framework
        // re-enters mainFunction() to recover", but Threaded's loop calls mainFunction()
        // again on the next iteration whether or not it threw - so the re-throw bought
        // no recovery at all. All it did was reach Threaded's catch-all, which logs
        // every mainFunction exception at CRITICAL. The result: a transient RPC hiccup
        // that recovered on the first attempt one second later still painted a red
        // CRITICAL line, making a healthy sync look like a failing node.
        //
        // Swallowing it here keeps the recovery identical and lets this class report
        // the failure at the severity it actually has. A genuine unrecoverable fault
        // still escalates: the give-up path above logs CRITICAL at 10 attempts.
        log->addMessage("Sync interrupted at block " + std::to_string(_lastErrorHeight) +
            ": " + _lastError + " - recovering on the next pass.", Log::WARNING);
    } catch (...) {
        try { AppMain::GetInstance()->getDatabase()->abortTransaction(); } catch (...) {}
        // Non-std::exception failure - still record something useful, never "unknown".
        _lastPassFailed = true;
        _lastError = "non-standard (non-std::exception) failure";
        _lastErrorHeight = _height;
        //same reasoning as above: recovery happens on re-entry, not via the throw
        log->addMessage("Sync interrupted at block " + std::to_string(_lastErrorHeight) +
            ": non-standard exception - recovering on the next pass.", Log::WARNING);
    }
}

/**
 * Waits, but gives up as soon as a shutdown is requested so a pause can never hold up an exit.
 * (from mctrivia 90f0ea6 - replaces the raw sleep_for calls that made a shutdown wait out the
 * full backoff.)
 * @param seconds - how long to wait for
 */
void ChainAnalyzer::pause(unsigned int seconds) {
    for (unsigned int i = 0; i < seconds * 2; i++) {
        if (stopRequested()) return;
        this_thread::sleep_for(chrono::milliseconds(500));
    }
}

void ChainAnalyzer::shutdownFunction() {
    _state = STOPPED;
    watchdogStop();
}

/*
██╗    ██╗ █████╗ ████████╗ ██████╗██╗  ██╗██████╗  ██████╗  ██████╗
██║    ██║██╔══██╗╚══██╔══╝██╔════╝██║  ██║██╔══██╗██╔═══██╗██╔════╝
██║ █╗ ██║███████║   ██║   ██║     ███████║██║  ██║██║   ██║██║  ███╗
██║███╗██║██╔══██║   ██║   ██║     ██╔══██║██║  ██║██║   ██║██║   ██║
╚███╔███╔╝██║  ██║   ██║   ╚██████╗██║  ██║██████╔╝╚██████╔╝╚██████╔╝
 ╚══╝╚══╝ ╚═╝  ╚═╝   ╚═╝    ╚═════╝╚═╝  ╚═╝╚═════╝  ╚═════╝  ╚═════╝
 */

long long ChainAnalyzer::steadySeconds() {
    return chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now().time_since_epoch()).count();
}

void ChainAnalyzer::watchdogStart() {
    if (_watchdogRunning) return;
    _watchdogRunning = true;
    _watchdogThread = std::thread(&ChainAnalyzer::watchdogTask, this);
}

void ChainAnalyzer::watchdogStop() {
    _watchdogRunning = false;
    if (_watchdogThread.joinable()) _watchdogThread.join();
}

/**
 * Records what the analyzer is about to do so the watchdog can name it if it never comes back
 * @param step - human readable description, eg "block 24081128 transaction abc123..."
 */
void ChainAnalyzer::watchdogWorkingOn(const string& step) {
    {
        lock_guard<mutex> lock(_watchdogMutex);
        _watchdogStep = step;
    }
    _watchdogSince = steadySeconds();
}

/**
 * Says the analyzer is deliberately doing nothing(waiting for a new block, or shutting down)
 * so the watchdog stays quiet
 */
void ChainAnalyzer::watchdogIdle() {
    _watchdogSince = 0;
}

/**
 * Complains whenever a single step has been running for longer than _stallWarningSeconds, and
 * again every _stallWarningSeconds after that for as long as it keeps running.
 *
 * Everything the analyzer logs is written after a block completes, so a step that blocks forever
 * produces no output at all - which is what a node stuck on a single issuance looked like from
 * the outside.  The message names the block and transaction so the cause can actually be found.
 */
void ChainAnalyzer::watchdogTask() {
    Log* log = Log::GetInstance();
    long long warnedForSince = 0;
    long long nextWarnAfter = _stallWarningSeconds;

    while (_watchdogRunning) {
        this_thread::sleep_for(chrono::milliseconds(200));

        long long since = _watchdogSince;
        if (since == 0) continue; //idle on purpose

        //a different step than the one last warned about starts the count over
        if (since != warnedForSince) {
            warnedForSince = since;
            nextWarnAfter = _stallWarningSeconds;
        }

        long long elapsed = steadySeconds() - since;
        if (elapsed < nextWarnAfter) continue;
        nextWarnAfter = elapsed + _stallWarningSeconds;
        _stallWarnings++;

        string step;
        {
            lock_guard<mutex> lock(_watchdogMutex);
            step = _watchdogStep;
        }
        log->addMessage("Still working on " + step + " after " + to_string(elapsed) +
                                " seconds.  Sync is not frozen, it is waiting on something outside the node - "
                                "usually the IPFS daemon, DigiByte Core, or a storage pool server",
                        Log::WARNING);
    }
}

/*
██████╗ ██╗  ██╗ █████╗ ███████╗███████╗███████╗
██╔══██╗██║  ██║██╔══██╗██╔════╝██╔════╝██╔════╝
██████╔╝███████║███████║███████╗█████╗  ███████╗
██╔═══╝ ██╔══██║██╔══██║╚════██║██╔══╝  ╚════██║
██║     ██║  ██║██║  ██║███████║███████╗███████║
╚═╝     ╚═╝  ╚═╝╚═╝  ╚═╝╚══════╝╚══════╝╚══════╝
 */

/**
 * Fork/reorg recovery. Compares the DigiByte Core block hash at the current
 * height against the hash we expect (_nextHash). If they differ the local chain
 * reorganized, so it walks backwards one block at a time until the stored and
 * live hashes agree, then deletes all DB data at and above that point. If the
 * rewind reaches a height that was already pruned, it calls restart() to resync
 * from block 1. No-op when no fork is detected.
 */
/**
 * P031-D01: the hash to resume from at height: the one the index stored, so phaseRewind can compare
 * it with Core's.  Height 1 is the network seed row and a missing row (headers batched before the
 * asset era) has nothing to compare; both keep the previous behaviour (Core's hash).
 */
string ChainAnalyzer::resumeHash(unsigned int height) {
    AppMain* main = AppMain::GetInstance();
    if (height > 1) {
        try {
            return main->getDatabase()->getBlockHash(height);
        } catch (const Database::exceptionDataPruned&) {
            //no stored row: fall through
        }
    }
    return main->getDigiByteCore()->getBlockHash(height);
}

void ChainAnalyzer::phaseRewind() {
    Log* log = Log::GetInstance();
    watchdogWorkingOn("rewinding from height " + to_string(_height));

    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();
    DigiByteCore* dgb = main->getDigiByteCore();

    //check if we need to rewind (blockchain fork detected).  P03-D02: a height above Core's active
    //tip has no Core hash (a reorganisation to a chain with fewer blocks); it is treated as a fork
    //instead of calling getblockhash for a height Core does not have, which threw on every pass
    const uint coreHeight = dgb->getBlockCount();
    auto coreHashAt = [&](unsigned int h) -> string {
        return (h > coreHeight) ? string() : dgb->getBlockHash(h);
    };
    string hash = coreHashAt(_height);
    //P03-D04: _nextHash is taken from Core itself at startup and after a sync error, so a
    //reorganisation that happened BELOW _height while DigiAssetWindows was stopped (or between
    //passes) was never seen and the index kept rows from blocks Core had abandoned.  The last
    //committed block is compared with Core as well; a mismatch walks back like any other fork.
    if ((hash == _nextHash) && (_height > 1)) {
        try {
            if (db->getBlockHash(_height - 1) != coreHashAt(_height - 1)) _nextHash = SHORTER_CHAIN_SENTINEL;
        } catch (const Database::exceptionDataPruned&) {
            //block not stored (pruned header range): nothing to compare, as before
        }
    }
    if (hash != _nextHash) {
        //Only logged once there is really something to rewind. Upstream (90f0ea6) hit
        //millions of meaningless "Rewinding Phase Started" lines by logging this before
        //the fork check; this message was already inside the check, and names the block.
        //It is written once the depth is known: see below.
        _state = ChainAnalyzer::REWINDING;

        //rewind until correct
        unsigned int originalHeight = _height;
        while (hash != _nextHash) {
            _height--;
            hash = coreHashAt(_height);
            try {
                _nextHash = db->getBlockHash(_height);
            } catch (const Database::exceptionDataPruned& e) {
                //we rolled back to point that has been pruned so restart chain analyser
                log->addMessage("Rewound blocks past prune point.  Need to restart sync", Log::WARNING);
                restart();
                return;
            }
        }
        //DigiByte's 15-second blocks across five algorithms make a 1-2 block reorganisation
        //routine, so only a deeper one is a warning
        unsigned int depth = originalHeight - _height;
        log->addMessage("Fork detected at block " + std::to_string(originalHeight) + " - rewound " +
                                to_string(depth) + (depth == 1 ? " block" : " blocks") +
                                (depth <= 2 ? " (a normal DigiByte chain reorganisation)" : ""),
                        (depth <= 2) ? Log::INFO : Log::WARNING);

        //delete all data above & including _height
        db->clearBlocksAboveHeight(_height);

        //a chain that keeps reorganising back to the same height is either a very busy fork or
        //something undoing the same work over and over.  Rewinds are normal so the first few are
        //left alone, but past that stop hammering the node and the disk
        if (static_cast<unsigned int>(_height) == _lastRewindHeight) {
            _repeatRewindCount++;
        } else {
            _lastRewindHeight = _height;
            _repeatRewindCount = 1;
        }
        if (_repeatRewindCount > REWINDS_TO_SAME_HEIGHT_BEFORE_PAUSE) {
            log->addMessage("Rewound to height " + to_string(_height) + " " + to_string(_repeatRewindCount) +
                                    " times in a row.  Waiting " + to_string(REPEAT_FAILURE_PAUSE_SECONDS) +
                                    " seconds before carrying on",
                            Log::WARNING);
            pause(REPEAT_FAILURE_PAUSE_SECONDS);
        }
    }
}

/**
 * The main indexing loop. Starting at the current height it fetches each block
 * from DigiByte Core (using verbose/verbosity-2 RPC to pull a block plus all its
 * transactions in one call during bulk catch-up), updates the sync state to the
 * number of blocks behind, and — for blocks at/after the DigiAssets activation
 * height (or when storing non-asset UTXOs) — processes every transaction inside
 * a DB transaction. It logs per-block or per-100-block timing/ETA, invalidates
 * the RPC cache on new tip blocks, prunes when due, and once caught up polls
 * every 500ms for the next block. Batches header inserts for pre-asset blocks.
 * Returns when the chain tip changes under it (to re-enter rewind) or when stop
 * is requested.
 */
void ChainAnalyzer::phaseSync() {
    Log* log = Log::GetInstance();

    AppMain* main = AppMain::GetInstance();
    Database* db = main->getDatabase();
    DigiByteCore* dgb = main->getDigiByteCore();

    //start syncing
    watchdogWorkingOn("looking up block " + to_string(_height) + " in DigiByte Core");
    string hash = dgb->getBlockHash(_height);
    bool fastMode = false;
    chrono::steady_clock::time_point beginTime;
    chrono::steady_clock::time_point beginTotalTime;
    long totalProcessed = 0;
    int insertBatch = 0;
    bool pipelineActive = false; // whether the background prefetch producer is running
    int blocksSinceCheckpoint = 0; // WAL auto-checkpoint is disabled (Database ctor), so flush it ourselves
    auto lastCheckpointTime = chrono::steady_clock::now();
    stringstream ss;

    //first asset processed height comes from the genesis-bound network profile (DSIP-0001):
    //mainnet keeps the historical 8432316, regtest starts at 0, anything unidentified keeps 8432316
    const int assetStartHeight = static_cast<int>(DSAsset::activeAssetStartHeight());
    bool needsAssetInit = (shouldStoreNonAssetUTXO() || (_height >= assetStartHeight));
    blockinfo_t blockData = needsAssetInit ? dgb->getBlockVerbose(hash) : dgb->getBlock(hash);

    while ((hash == _nextHash) && !stopRequested()) {
        if (totalProcessed == 0) {
            beginTotalTime = chrono::steady_clock::now();
        }

        //Thaw Day: from this height only DigiByte Core v9.26.6+ follows the right chain.  A node
        //that started on an older DigiByte (allowed while the height was still ahead) must not
        //index past it.  Throwing here - before this block's database transaction - hands it to
        //the normal recovery path, which logs the cause and keeps retrying with back-off, so
        //indexing resumes on its own once DigiByte is upgraded.  Asked once, then remembered
        if (!_thawDayNodeOk && (_height >= static_cast<int>(DigiAssetConstants::THAW_DAY_HEIGHT))) {
            int nodeVersion = dgb->getNodeVersion();
            if ((nodeVersion > 0) && (nodeVersion < DigiByteCore::THAW_DAY_NODE_VERSION)) {
                throw runtime_error("DigiByte Core " + to_string(nodeVersion) + " is too old to index past Thaw Day (block " +
                                    to_string(DigiAssetConstants::THAW_DAY_HEIGHT) +
                                    ") - upgrade DigiByte Core to " + DigiByteCore::RECOMMENDED_NODE_DOWNLOAD +
                                    " (9.26.6 is the oldest allowed); indexing resumes by itself once it is");
            }
            if (nodeVersion > 0) _thawDayNodeOk = true; //0 = no answer: ask again next block
        }

        //determine sync mode
        _state = 0 - blockData.confirmations;
        bool bulkSync = (_state < -110);
        //bulk sync skips the cache invalidation below, so the rpc cache must not hold anything
        //meanwhile - an answer cached now would be served long after the chain moved on
        AppMain::GetInstance()->getRpcCache()->setBulkSync(bulkSync);
        bool needsAssetProcessing = (shouldStoreNonAssetUTXO() || (_height >= assetStartHeight));
        if (!_showAllBlockSyncTime && (_height % 100 == 0)) fastMode = bulkSync;

        // Pipeline disabled for stability — direct RPC only

        //show processing block
        if (fastMode) {
            if (_height % 100 == 0) {
                ss << "processed blocks: " << setw(9) << _height << " to " << setw(9) << (_height + 99);
                beginTime = chrono::steady_clock::now();
            }
        } else {
            ss << "processed block: " << setw(9) << _height;
            beginTime = chrono::steady_clock::now();
        }
        if (!fastMode) ss << "(" << setw(8) << (_state + 1) << ") ";

        //P031-D02: the block the recovery kept (committed, and still Core's block at this height,
        //or phaseRewind would have cleared it) is not processed twice
        bool alreadyCommitted = false;
        if (_resumeAfterCommitted) {
            _resumeAfterCommitted = false;
            unsigned int ch = 0;
            std::string chash;
            alreadyCommitted = db->dsGetCommittedAnchor(ch, chash) && (ch == static_cast<unsigned int>(_height)) &&
                               (chash == blockData.hash) && (blockData.hash == hash);
        }

        //record the oracle DGB/USD price this block commits to, if any.  (Was called twice in a
        //row: merge 0be3b9a kept both copies of the same change.  Harmless to the data - the
        //epoch guard and INSERT OR IGNORE - but on blocks with no commitment yet the second
        //call fetched the coinbase from DigiByte Core again for nothing.)
        if (shouldTrackDigiDollar() && !blockData.tx.empty() && !alreadyCommitted) {
            captureOracleCommitment(blockData.height, blockData.tx[0]);
        }

        //process each tx in block
        if (needsAssetProcessing && !alreadyCommitted) {
            _changedAddresses.clear(); //anything left by a block that threw part way
            db->startTransaction();
            for (string& tx: blockData.tx)
                processTX(tx, blockData.height);
            //DSIP-0001 committed anchor: written in the same database transaction as the block's
            //transactions, so a reader that sees the anchor sees exactly the data it names.  The
            //header of the NEXT block is inserted outside this transaction and is never an anchor.
            db->dsSetCommittedAnchor(blockData.height, blockData.hash);
            db->endTransaction();

            //invalidate rpc caches for every address the block changed, in one pass and only
            //once the block is committed (processTX collects them; empty during bulk sync)
            if (!_changedAddresses.empty()) {
                auto clearStart = chrono::steady_clock::now();
                std::sort(_changedAddresses.begin(), _changedAddresses.end());
                _changedAddresses.erase(std::unique(_changedAddresses.begin(), _changedAddresses.end()), _changedAddresses.end());
                AppMain::GetInstance()->getRpcCache()->addressesChanged(_changedAddresses);
                _changedAddresses.clear();
                _clearAddressCacheRunTime += chrono::duration_cast<chrono::microseconds>(chrono::steady_clock::now() - clearStart).count();
                _clearAddressCacheRunCount++;
            }
        }

        if (!fastMode && !alreadyCommitted) {
            //near the tip: let event stream subscribers know a block was processed
            EventBroadcaster::GetInstance()->broadcast(
                    "{\"event\":\"newBlock\",\"height\":" + to_string(_height) +
                    ",\"blocksBehind\":" + to_string(0 - _state) + "}");
        }

        //show run time stats
        totalProcessed++;
        // Log profiling every 500 blocks
        if (fastMode && (_height % 500 == 499) && _processTransactionRunCount > 0) {
            log->addMessage("PERF: " + to_string(_processTransactionRunCount) + " txs"
                + " rpc=" + to_string(_processTransactionRunTime/1000) + "ms"
                + " db=" + to_string(_saveTransactionRunTime/1000) + "ms"
                + " tx/blk=" + to_string(_processTransactionRunCount/500), Log::DEBUG);
            _processTransactionRunTime = 0; _processTransactionRunCount = 0;
            _saveTransactionRunTime = 0; _saveTransactionRunCount = 0;
        }
        if (fastMode) {
            if (_height % 100 == 99) {
                chrono::steady_clock::time_point endTime = chrono::steady_clock::now();
                unsigned long msRemaining = blockData.confirmations * chrono::duration_cast<chrono::milliseconds>(endTime - beginTotalTime).count() / totalProcessed;
                ss << " in " << setw(6) << chrono::duration_cast<chrono::milliseconds>(endTime - beginTime).count() / 100 << " ms per block - ";
                const unsigned long msPerMinute = 60000, msPerHour = 3600000, msPerDay = 86400000;
                if (msRemaining >= msPerDay * 2) {
                    ss << std::fixed << std::setprecision(1) << msRemaining / (double)msPerDay << " days left to sync";
                } else if (msRemaining >= msPerHour * 2) {
                    ss << std::fixed << std::setprecision(1) << msRemaining / (double)msPerHour << " hours left to sync";
                } else {
                    ss << std::fixed << std::setprecision(1) << msRemaining / (double)msPerMinute << " minutes left to sync";
                }
                log->addMessage(ss.str(), Log::DEBUG);
                ss.str(""); ss.clear();
            }
        } else {
            chrono::steady_clock::time_point endTime = chrono::steady_clock::now();
            ss << " in " << setw(6) << chrono::duration_cast<chrono::milliseconds>(endTime - beginTime).count() << " ms per block";
            log->addMessage(ss.str(), Log::DEBUG);
            ss.str(""); ss.clear();
        }

        //clear invalid RPC cached (skip during bulk sync - the cache holds nothing then, see
        //setBulkSync above)
        if (!bulkSync) {
            AppMain::GetInstance()->getRpcCache()->newBlockAdded();
        }

        //prune database
        phasePrune();

        //if fully synced pause until new block
        watchdogIdle(); //waiting for the chain to move is not a stall
        while (blockData.nextblockhash.empty()) {
            //a new block can be minutes away - don't hold up shutdown waiting for one
            if (stopRequested()) return;

            //see if any performance indexes need to be added(do before marking as synced will set state to BUSY if there is anything to do)
            db->executePerformanceIndex(_state);
            // Reached the tip. If the operator wants durable writes, restore them
            // now that the fast catch-up is done - but only after the deferred
            // performance indexes have all been built (they build faster under
            // the relaxed pragmas). One-time per run.
            if (_verifyDatabaseWrite && !_writeVerificationRestored &&
                !db->performanceIndexesPending()) {
                db->enableWriteVerification();
                _writeVerificationRestored = true;
                Log::GetInstance()->addMessage(
                    "Sync complete - durable write mode restored (verifydatabasewrite=1)", Log::INFO);
            }
            // Same moment, whatever the durability setting: give back the bulk-sync page
            // cache and mmap. No-op after the first time.
            if (!db->performanceIndexesPending()) db->useSteadyStateMemory();
            _state = SYNCED;
            totalProcessed = 0;
            chrono::milliseconds dura(500);
            this_thread::sleep_for(dura);
            // Idle at the tip - no blocks are being processed here, so flush the
            // WAL on a timer too (background writes still land in it otherwise).
            if (chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - lastCheckpointTime).count() >= 60) {
                db->walCheckpoint();
                lastCheckpointTime = chrono::steady_clock::now();
            }
            //one cheap call per tick while nothing changes: the tip is still the block we
            //are on.  This polled getblockhash + getblock every 500ms (4 RPC a second)
            //for a chain that moves once every 15 seconds
            try {
                if (dgb->getbestblockhash() == hash) continue;
            } catch (...) {
                //fall through to the full check, which reports errors the usual way
            }
            //P03-D02: Core's active chain may now be shorter than _height (reorganisation to fewer blocks)
            string currentHash = (dgb->getBlockCount() < static_cast<uint>(_height)) ? string() : dgb->getBlockHash(_height);
            if (hash != currentHash) {
                if (pipelineActive) { dgb->stopPrefetch(); pipelineActive = false; }
                _state = REWINDING;
                return;
            }
            blockData = dgb->getBlock(hash);
        }

        //The block DigiDollar activated on has now been indexed by the normal sync path, so record
        //it (upstream f37d61d/38dcc31). The marker is the only thing that tells a later start this
        //database already has DigiDollar in it, and it used to be written solely by
        //phaseDigiDollarBackfill. That left any database built by syncing FORWARD claiming height
        //0, so the next start rewound all the way back here to redo work that was already done.
        //That matters to this fork specifically: the fast-sync snapshot ships a prebuilt chain.db,
        //and without this every node restoring from it would rewind ~212,000 blocks on its first
        //restart for nothing.
        if (shouldTrackDigiDollar() &&
            (_height == static_cast<int>(DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT))) {
            db->setDigiDollarSyncHeight(DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT);
        }

        //advance to next block
        _nextHash = blockData.nextblockhash;
        _height++;

        // Get the next block. When pipelining is enabled and we're deep in
        // asset-era bulk sync, pull the block a background thread already
        // fetched while we were committing this one (overlapping RPC with DB
        // work). Only engages >110 behind, where a reorg can't reach the sync
        // frontier; near the tip we run fully serial (with the per-100 fork
        // check) exactly as before.
        bool wantPipeline = _pipelineSync && needsAssetProcessing && bulkSync && !_nextHash.empty();
        if (wantPipeline) {
            if (!pipelineActive) {
                dgb->startPrefetch(_nextHash); // producer walks forward from here
                pipelineActive = true;
                log->addMessage("Pipeline sync ENABLED (background block prefetch)", Log::INFO);
            }
            DigiByteCore::PrefetchedBlock pb;
            if (!dgb->getNextPrefetchedBlock(pb)) {
                dgb->stopPrefetch();
                pipelineActive = false;
                return; // producer stopped with nothing (shutdown)
            }
            if (pb.error) {
                dgb->stopPrefetch();
                pipelineActive = false;
                std::rethrow_exception(pb.error); // surface the RPC failure - no silent hang
            }
            if (pb.endOfChain) {
                // Producer reached the tip; fall back to a serial fetch.
                dgb->stopPrefetch();
                pipelineActive = false;
                hash = _nextHash;
                blockData = dgb->getBlockVerbose(hash);
            } else {
                dgb->loadPrefetchedTxCache(std::move(pb.txData));
                blockData = pb.info;
                hash = blockData.hash;
                // Safety net: the producer walks the same chain we advance, so
                // heights must stay in lockstep. If they ever diverge, bail to
                // serial rather than process a mismatched block.
                if ((unsigned int) blockData.height != _height) {
                    dgb->stopPrefetch();
                    pipelineActive = false;
                    log->addMessage("Pipeline height desync — reverting to serial fetch", Log::WARNING);
                    hash = dgb->getBlockHash(_height);
                    blockData = dgb->getBlockVerbose(hash);
                }
            }
        } else {
            if (pipelineActive) {
                dgb->stopPrefetch(); // leaving bulk region / nearing tip
                pipelineActive = false;
                log->addMessage("Pipeline sync disabled (serial mode)", Log::INFO);
            }
            //use verbosity 2 during bulk sync to get all TX data in one call
            if (bulkSync && (_height % 100 != 0)) {
                hash = _nextHash;
            } else {
                hash = dgb->getBlockHash(_height);
            }
            if (needsAssetProcessing && bulkSync) {
                blockData = dgb->getBlockVerbose(hash); // 1 RPC call = block + all TXs
            } else {
                blockData = dgb->getBlock(hash);
            }
        }

        //save block header to database (batched for pre-asset blocks)
        if (!needsAssetProcessing && insertBatch == 0) {
            db->startTransaction();
        }
        db->insertBlock(blockData.height, blockData.hash, blockData.time, blockData.algo, blockData.difficulty);
        if (!needsAssetProcessing) {
            insertBatch++;
            if (insertBatch >= 100) {
                db->endTransaction();
                insertBatch = 0;
            }
        }

        // Auto-checkpoint is disabled on the main connection (see Database ctor),
        // so the WAL grows unbounded otherwise. Flush it via the dedicated
        // checkpoint connection every ~2500 blocks OR every 60s (whichever comes
        // first), but only when no header-batch transaction is open
        // (insertBatch == 0) so TRUNCATE can fully reset the WAL. PASSIVE/TRUNCATE
        // on a separate connection never touches the main connection's cursors -
        // safe mid-sync.
        bool ckptDue = (++blocksSinceCheckpoint >= 2500) ||
                       (chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - lastCheckpointTime).count() >= 60);
        if (ckptDue && insertBatch == 0) {
            db->walCheckpoint();
            blocksSinceCheckpoint = 0;
            lastCheckpointTime = chrono::steady_clock::now();
        }
    }

    //cleanup
    if (pipelineActive) dgb->stopPrefetch(); // stop-requested / loop exit — join the producer
    if (insertBatch > 0) db->endTransaction();
    db->walCheckpoint(); // final flush + shrink the WAL when we reach the tip / pause
}

/**
 * Reads the DigiDollar oracle price commitment out of a block's coinbase.
 *
 * Roughly two thirds of blocks carry one, but every block inside a 40 block epoch republishes the
 * same consensus value, so only the first block of each new epoch is worth reading.  Skipping the
 * rest keeps this to one extra getrawtransaction per 40 blocks instead of one per block, which
 * matters a great deal during the activation backfill.
 *
 * @param height       block being processed
 * @param coinbaseTxid txid of the block's coinbase transaction
 */
void ChainAnalyzer::captureOracleCommitment(unsigned int height, const string& coinbaseTxid) {
    if (height < DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT) return;

    unsigned int epoch = height / DigiAssetConstants::DIGIDOLLAR_ORACLE_EPOCH_LENGTH;
    if ((epoch != 0) && (epoch <= _lastOracleEpoch)) return; //already have this epoch

    AppMain* main = AppMain::GetInstance();
    try {
        getrawtransaction_t coinbase = main->getDigiByteCore()->getRawTransaction(coinbaseTxid);
        DigiDollar::OracleCommitment commitment;
        if (!DigiDollar::findOracleCommitment(coinbase, commitment)) return; //miner published none

        main->getDatabase()->addDigiDollarRate(height, commitment.epoch, commitment.price,
                                               static_cast<unsigned int>(commitment.timestamp),
                                               commitment.participants);
        _lastOracleEpoch = commitment.epoch;
    } catch (const exception& e) {
        //A missing or unreadable commitment is not fatal - the price is republished every epoch,
        //so the next one recovers.  Never let it stop the chain sync.
        Log::GetInstance()->addMessage(
                "Could not read DigiDollar oracle commitment at height " + to_string(height) + ": " + e.what(),
                Log::WARNING);
    }
}

/**
 * Prunes historical data when the current height is a pruning boundary. Asks
 * pruneMax() for the height to prune up to (0 = not now / disabled) and, based
 * on the enabled prune flags, tells the DB to drop exchange, UTXO, and vote
 * history below that height. Exchange pruning keeps an extra leniency window so
 * recent exchange-rate lookups still work.
 */
void ChainAnalyzer::phasePrune() {

    //check if time to prune
    unsigned int pruneHeight = pruneMax(_height);
    if (pruneHeight == 0) return;

    //prune the data
    Database* db = AppMain::GetInstance()->getDatabase();

    //Phase 03.1: an index bound to the DigiScript full-history verification profile is never
    //pruned, whatever the configuration says later (startup refuses a pruning configuration;
    //this is the second line).  Leaving the profile needs a different database.
    if (db->getFullHistoryBound()) {
        if (!_fullHistoryPruneRefused) {
            Log::GetInstance()->addMessage("Pruning refused: this database is bound to the full-history verification profile", Log::CRITICAL);
            _fullHistoryPruneRefused = true;
        }
        return;
    }
    if (shouldPruneExchangeHistory()) db->pruneExchange(min(pruneHeight, _height - DigiAsset::EXCHANGE_RATE_LENIENCY));
    if (shouldPruneUTXOHistory()) db->pruneUTXO(pruneHeight);
    if (shouldPruneVoteHistory()) db->pruneVote(pruneHeight);
}

/**
 * Wipes the entire database and resets the analyzer to block 1 so syncing starts
 * over from genesis. Used when a rewind lands past the prune point.
 */
void ChainAnalyzer::restart() {
    Database* db = AppMain::GetInstance()->getDatabase();
    db->reset();
    _height = 1;
    _nextHash = DIGIBYTE_BLOCK1_HASH;
}

/*
██████╗ ██████╗  ██████╗  ██████╗███████╗███████╗███████╗
██╔══██╗██╔══██╗██╔═══██╗██╔════╝██╔════╝██╔════╝██╔════╝
██████╔╝██████╔╝██║   ██║██║     █████╗  ███████╗███████╗
██╔═══╝ ██╔══██╗██║   ██║██║     ██╔══╝  ╚════██║╚════██║
██║     ██║  ██║╚██████╔╝╚██████╗███████╗███████║███████║
╚═╝     ╚═╝  ╚═╝ ╚═════╝  ╚═════╝╚══════╝╚══════╝╚══════╝
 */

/**
 * Processes a single transaction by id at the given height: parses it (as a
 * DigiByteTransaction, which decodes any DigiAsset payload and, when configured,
 * drops non-asset UTXOs), writes it to the database, and — outside of bulk sync
 * — adds every input/output address it touched to _changedAddresses, which
 * phaseSync invalidates in the RPC cache once the block commits. Also
 * accumulates the profiling timers for parse and save.
 */
void ChainAnalyzer::processTX(const string& txid, unsigned int height) {
    //get raw transaction
    std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();
    DigiByteTransaction tx(txid, height, !_storeNonAssetUTXOs);
    auto duration = std::chrono::steady_clock::now() - startTime;
    _processTransactionRunTime += std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    _processTransactionRunCount++;

    //add transaction to database
    startTime = std::chrono::steady_clock::now();
    tx.addToDatabase();
    duration = std::chrono::steady_clock::now() - startTime;
    _saveTransactionRunTime += std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    _saveTransactionRunCount++;

    //note the changed addresses for the rpc cache, and send events (skip during bulk sync)
    if (_state >= -110) {
        vector<string> addresses;
        size_t inputCount = tx.getInputCount();
        for (size_t i = 0; i < inputCount; i++) {
            addresses.emplace_back(tx.getInput(i).address);
        }
        size_t outputCount = tx.getOutputCount();
        for (size_t i = 0; i < outputCount; i++) {
            addresses.emplace_back(tx.getOutput(i).address);
        }
        std::sort(addresses.begin(), addresses.end());
        auto last = std::unique(addresses.begin(), addresses.end());
        addresses.erase(last, addresses.end());
        //the cache is invalidated once per block, after the commit (see phaseSync)
        _changedAddresses.insert(_changedAddresses.end(), addresses.begin(), addresses.end());

        //let event stream subscribers know about asset activity.  Only asset bearing
        //transactions get events so there is no firehose during initial sync
        if (tx.isIssuance() || tx.isTransfer(true) || tx.isBurn(true)) {
            EventBroadcaster* events = EventBroadcaster::GetInstance();

            //unique list of asset ids involved(inputs too - a full burn has no asset outputs)
            vector<string> assetIds;
            for (size_t i = 0; i < inputCount; i++) {
                for (const DigiAsset& asset: tx.getInput(i).assets) assetIds.emplace_back(asset.getAssetId());
            }
            for (size_t i = 0; i < outputCount; i++) {
                for (const DigiAsset& asset: tx.getOutput(i).assets) assetIds.emplace_back(asset.getAssetId());
            }
            sort(assetIds.begin(), assetIds.end());
            assetIds.erase(unique(assetIds.begin(), assetIds.end()), assetIds.end());
            string assetIdJson;
            for (const string& id: assetIds) {
                if (!assetIdJson.empty()) assetIdJson += ",";
                assetIdJson += "\"" + id + "\"";
            }

            string type = tx.isIssuance() ? "assetIssued" : (tx.isBurn(true) ? "assetBurn" : "assetTransfer");
            events->broadcast("{\"event\":\"" + type + "\",\"assetIds\":[" + assetIdJson +
                              "],\"txid\":\"" + txid + "\",\"height\":" + to_string(height) + "}");

            //addresses whose holdings changed(list deduped above; asset ids and addresses
            //are base58/bech32 so no json escaping needed)
            string addressJson;
            for (const string& address: addresses) {
                if (address.empty()) continue;
                if (!addressJson.empty()) addressJson += ",";
                addressJson += "\"" + address + "\"";
            }
            events->broadcast("{\"event\":\"balanceChanged\",\"addresses\":[" + addressJson +
                              "],\"txid\":\"" + txid + "\",\"height\":" + to_string(height) + "}");
        }

        //DigiDollar activity gets its own events for the same reason asset activity does - it is
        //rare enough not to flood subscribers during sync.
        //
        //Placed INSIDE this fork's `_state >= -110` guard, unlike upstream: our `addresses` list
        //is built here rather than at function scope, and our asset events already sit behind the
        //same guard. Keeping DigiDollar with them means one consistent policy - and it matters
        //most during the ~154k-block activation backfill, which would otherwise fire an event per
        //DigiDollar transaction at every subscriber while the node is deep in bulk sync.
        //(A second, unguarded copy of this event used to follow the guard, so every DigiDollar
        //transaction near the tip was broadcast twice. Its ddAddresses field lives here now.)
        if (tx.isDigiDollarTransaction()) {
            EventBroadcaster* events = EventBroadcaster::GetInstance();

            uint64_t amount = 0;
            for (const auto& ddOutput: tx.getDigiDollarOutputs()) amount += ddOutput.second;

            string type = tx.isDigiDollarMint()
                                  ? "digiDollarMint"
                                  : (tx.isDigiDollarRedeem() ? "digiDollarRedeem" : "digiDollarTransfer");

            string addressJson;
            for (const string& address: addresses) {
                if (address.empty()) continue;
                if (!addressJson.empty()) addressJson += ",";
                addressJson += "\"" + address + "\"";
            }

            //DD... form of each address that received DigiDollar, as DigiByte wallets show it.
            //"addresses" keeps the dgb1p form so existing subscribers see no change
            string ddAddressJson;
            for (const auto& ddOutput: tx.getDigiDollarOutputs()) {
                string dd;
                for (size_t i = 0; i < outputCount; i++) {
                    if (tx.getOutput(i).vout != ddOutput.first) continue;
                    dd = DigiDollar::toDigiDollarAddress(tx.getOutput(i).address);
                    break;
                }
                if (dd.empty() || (ddAddressJson.find("\"" + dd + "\"") != string::npos)) continue;
                if (!ddAddressJson.empty()) ddAddressJson += ",";
                ddAddressJson += "\"" + dd + "\"";
            }

            //cents is the protocol's own unit, so it is reported without conversion
            events->broadcast("{\"event\":\"" + type + "\",\"cents\":" + to_string(amount) +
                              ",\"addresses\":[" + addressJson + "],\"ddAddresses\":[" + ddAddressJson + "],\"txid\":\"" + txid +
                              "\",\"height\":" + to_string(height) + "}");
        }
    }
}


/**
 * Gets the current sync state
 */
int ChainAnalyzer::getSync() const {
    return _state;
}
unsigned int ChainAnalyzer::getSyncHeight() const {
    return _height;
}
