//
// Created by mctrivia on 02/02/23.
//
// ChainAnalyzer — the node's blockchain indexing engine.
//
// Runs on its own worker thread (extends Threaded). It walks the DigiByte
// chain block-by-block from the local DigiByte Core RPC, hands each transaction
// to DigiByteTransaction for DigiAsset parsing, and persists the results into
// the Database. It also handles fork rewinds (rolling back when the local chain
// reorganizes) and periodic pruning of historical data to keep the DB small.
// Sync progress (getSync()/getSyncHeight()) is what the ConsoleDashboard and
// RPC report. This is the core of the DigiAssetWindows.exe node deployable.
//

#ifndef DIGIBYTECORE_CHAINANALYZER_H
#define DIGIBYTECORE_CHAINANALYZER_H

#define DIGIBYTE_BLOCK1_HASH "4da631f2ac1bed857bd968c67c913978274d8aabed64ab2bcebc1665d7f4d3a0";

#define PRUNE_INTERVAL_DIVISOR 8
//higher numbers will prune more often.  Do not set higher then 100

#include "Database.h"
#include "DigiByteCore.h"
#include "Threaded.h"
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>

/**
 * Blockchain analyzer/indexer worker. Owns the sync loop that reads blocks from
 * DigiByte Core, extracts DigiAsset data, writes it to the Database, and prunes
 * old history. State is exposed as an int (SYNCED / STOPPED / INITIALIZING /
 * REWINDING / BUSY, or a negative "blocks behind" count while catching up).
 * Config (prune settings, what to store/pin) loads from and saves to config.cfg.
 */
class ChainAnalyzer : public Threaded {
public:
    //constructor/destructor
    explicit ChainAnalyzer();
    ~ChainAnalyzer();

    //trackdigidollar as loaded - public so the web console can say "not tracked"
    //instead of showing a DigiDollar index that will never finish
    bool shouldTrackDigiDollar() const;
    int getPruneAge() const; //Phase 03.1: -1 = pruning disabled

    //load/save config
    void setFileName(const std::string& fileName);
    void saveConfig();
    void loadConfig();
    void loadFake(unsigned int databaseHeight, int syncLevel);

    //set config values
    void setPruneAge(int age); //-1 disable pruning
    void setPruneExchangeHistory(bool shouldPrune);
    void setPruneUTXOHistory(bool shouldPrune);
    void setPruneVoteHistory(bool shouldPrune);
    void setStoreNonAssetUTXO(bool shouldStore);
    void setTrackDigiDollar(bool shouldTrack);

    //running state modifiers
    void restart(); //erases all data and starts syncing over from block 1

    //SYNCING is anything <0 where the number is how many blocks behind it is
    static const int SYNCED = 0;
    static const int STOPPED = 1;
    static const int INITIALIZING = 2;
    static const int REWINDING = 3;
    static const int BUSY = 4;

    //What phaseRangeOverflowRepair found on this start (shown by the dashboard, the web console and
    ///api/status.json - see RangeOverflowStatus.h; the maintenance task restores a snapshot on NEEDS_RESYNC)
    static const int RANGE_REPAIR_UNKNOWN = 0;      //not checked yet (still starting)
    static const int RANGE_REPAIR_DONE = 1;         //re-read (or never indexed past the height on old code)
    static const int RANGE_REPAIR_NEEDS_RESYNC = 2; //pruned above the repair height: cannot re-read here
    static const int RANGE_REPAIR_OFF = 3;          //rangeoverflowrepairfrom=0
    static const int RANGE_REPAIR_RETRYING = 4;     //the rewind failed and was rolled back; retried next start
    int getRangeOverflowRepairState() const { return _rangeRepairState.load(); }

    //get state
    int getSync() const;
    unsigned int getSyncHeight() const;

    /**
     * Builds a formatted multi-line table of accumulated timing stats (total,
     * average, and count) for the three hot paths: transaction processing,
     * transaction saving, and address-cache clearing. Read-only; used for
     * performance diagnostics.
     * @return the formatted table as a string
     */
    std::string printProfilingInfo() {
        long long totalDuration = _processTransactionRunTime;
        unsigned int transactions = _processTransactionRunCount;
        long long avgDuration = transactions > 0 ? totalDuration / transactions : 0;

        std::ostringstream oss;
        oss << std::right << std::setw(30) << "ChainAnalyzer Tx Process"
            << std::setw(20) << totalDuration
            << std::setw(20) << avgDuration
            << std::setw(20) << transactions << std::endl;

        totalDuration = _saveTransactionRunTime;
        transactions = _saveTransactionRunCount;
        avgDuration = transactions > 0 ? totalDuration / transactions : 0;

        oss << std::right << std::setw(30) << "ChainAnalyzer Tx Save"
            << std::setw(20) << totalDuration
            << std::setw(20) << avgDuration
            << std::setw(20) << transactions << std::endl;

        totalDuration = _clearAddressCacheRunTime;
        transactions = _clearAddressCacheRunCount;
        avgDuration = transactions > 0 ? totalDuration / transactions : 0;

        oss << std::right << std::setw(30) << "ChainAnalyzer Cache Clean"
            << std::setw(20) << totalDuration
            << std::setw(20) << avgDuration
            << std::setw(20) << transactions << std::endl;

        return oss.str();
    }

private:
    std::string _configFileName = "config.cfg";

    //thread overrides (called by the Threaded base class on its worker thread)
    void startupFunction() override; //recover DB from last shutdown, set initial height/state
    void mainFunction() override;    //the sync loop body (rewind + sync); re-entered on error
    void shutdownFunction() override;//mark state STOPPED on thread exit

    //config functions
    void resetConfig();
    unsigned int pruneMax(unsigned int height);
    bool shouldPruneExchangeHistory() const;
    bool shouldPruneUTXOHistory() const;
    bool shouldPruneVoteHistory() const;
    bool shouldStoreNonAssetUTXO() const;

    //state(for defaults see resetConfig() )
    std::atomic<int> _state{STOPPED}; // atomic: written by the analyzer thread AND the RPC/stats path
    std::atomic<int> _rangeRepairState{RANGE_REPAIR_UNKNOWN}; //read by the dashboard and web threads
    int _height;
    std::string _nextHash;
    //P031-D02: set by the in-process error recovery when the newest block is already committed
    //(anchor == that block): phaseSync then resumes after it instead of discarding and replaying it
    bool _resumeAfterCommitted = false;

    //config variables(chain data)
    int _pruneAge; //number of blocks to keep for roll back protection(-1 don't prune, default is 1 day)
    int _pruneInterval;
    bool _pruneExchangeHistory; //if true prune "exchange"
    bool _pruneUTXOHistory;     //if true prune "utxos"
    bool _pruneVoteHistory;     //if true prune "votes
    bool _storeNonAssetUTXOs;   //if false won't bother storing NonAsset UTXOS
    bool _trackDigiDollar;      //if false won't index DigiDollar balances, vaults or oracle prices
    int _rangeOverflowRepairFrom; //config rangeoverflowrepairfrom: first block re-read by phaseRangeOverflowRepair
    bool _verifyDatabaseWrite;  //if set to false will write without checking
    bool _showAllBlockSyncTime; //if true will not collapse blocks of 100 together when behind
    bool _pipelineSync;         //if true, prefetch the next block on a bg thread during deep bulk sync
    // Fast (relaxed-durability) pragmas are used for the whole genesis->tip
    // catch-up regardless of _verifyDatabaseWrite; if the operator wants durable
    // writes they're restored once at the tip. Tracks that one-time restore.
    bool _writeVerificationRestored = false;
    //set once DigiByte Core has been confirmed new enough to index past Thaw Day, so the node
    //version is asked for once rather than on every block (see phaseSync)
    bool _thawDayNodeOk = false;
    // True only when the PREVIOUS pass ended in an exception, so the recovery preamble in
    // mainFunction runs for an actual failure and nothing else. This used to be _hasRunOnce
    // ("has mainFunction been called before"), which is true forever after the first pass -
    // and phaseSync() also returns cleanly on a legitimate reorg (_state = REWINDING), so a
    // normal fork made the node log "Auto-recovered from a sync error at block <stale>.
    // Cause: unknown error", roll back a block that was never partially written, and bump the
    // error count toward the give-up threshold. All on a perfectly healthy node.
    bool _lastPassFailed = false;
    int _errorCount = 0;        //consecutive error count for backoff/stop
    unsigned int _errorStreakHeight = 0; //block of the previous failure; advancing past it clears the streak
    std::string _lastError;     //text of the last sync exception (for an informative recovery log)
    unsigned int _lastErrorHeight = 0; //block being processed when the last error was thrown

    //config variable(meta data) - need to be static or make entire thing singleton.  decided to make static
    static unsigned int _pinAssetIcon;
    static unsigned int _pinAssetDescription;
    static unsigned int _pinAssetExtra;
    static unsigned int _pinAssetPermanent;
    static std::map<std::string, int> _pinAssetExtraMimeTypes;

    //time stats
    long long _processTransactionRunTime = 0;
    unsigned int _processTransactionRunCount = 0;
    long long _saveTransactionRunTime = 0;
    unsigned int _saveTransactionRunCount = 0;
    long long _clearAddressCacheRunTime = 0;
    unsigned int _clearAddressCacheRunCount = 0;

    //addresses the block being processed changed (filled by processTX near the tip); the rpc
    //cache is invalidated for all of them in one pass once the block is committed
    std::vector<std::string> _changedAddresses;

    //wait for DigiByte Core to be able to serve a given height (false = shutdown requested)
    bool waitForCoreHeight(int height);

    //stall watchdog.  Progress is only logged once a block is finished, so a step that never
    //returns - a wedged IPFS daemon, an unreachable pool server, DigiByte Core not answering -
    //looked exactly like a node that had silently died.  This says what it is waiting on.
    //Complements waitForCoreHeight above: that one PREVENTS the startup race, this one
    //reports any step that hangs once running.
    std::atomic<bool> _watchdogRunning{false};
    std::atomic<long long> _watchdogSince{0}; //steady clock seconds the step started, 0 = idle
    std::mutex _watchdogMutex;
    std::string _watchdogStep;
    std::thread _watchdogThread;
    void watchdogTask();
    static long long steadySeconds();

    //repeated failure handling (from mctrivia 90f0ea6)
    static const unsigned int REWINDS_TO_SAME_HEIGHT_BEFORE_PAUSE = 3;
    static const unsigned int REPEAT_ERRORS_BEFORE_PAUSE = 10;
    static const unsigned int REPEAT_FAILURE_PAUSE_SECONDS = 15;
    unsigned int _lastRewindHeight = 0;   //height the last rewind landed on
    unsigned int _repeatRewindCount = 0;  //number of times in a row we have rewound to it
    bool _fullHistoryPruneRefused = false; //Phase 03.1: logged once
    void pause(unsigned int seconds); //sleeps but gives up early if a shutdown was requested
    // NOTE: upstream's _lastErrorMessage/_repeatErrorCount/handleSyncError are NOT carried
    // over. This fork already tracks the same thing as _lastError/_errorCount, and does it
    // by BLOCK HEIGHT (_errorStreakHeight) rather than by comparing error text: during a
    // long catch-up phaseSync() never returns, so a message-equality streak counts
    // unrelated hiccups spread over an hour as consecutive. Recovery also has to roll back
    // the partially-written block, which handleSyncError does not do. See mainFunction().

    //phases functions
    void phaseRewind(); //detect a fork at the current height and roll the DB back to the fork point
    std::string resumeHash(unsigned int height); //P031-D01: stored hash to compare with Core on resume
    void phaseSync();  //main catch-up/tip-follow loop: fetch, process, and store each block
    void phasePrune(); //drop history older than the prune window when it's time to prune
    void phaseDigiDollarBackfill(); //rewind to DigiDollar activation and re-scan when first enabled
    void phaseRangeOverflowRepair(); //re-read blocks decoded before the range-transfer overflow fix, once

    //highest oracle epoch already recorded.  Every block in an epoch republishes the same
    //commitment, so this lets the sync loop skip fetching the coinbase 39 times out of 40.
    unsigned int _lastOracleEpoch = 0;
    void captureOracleCommitment(unsigned int height, const std::string& coinbaseTxid);

    //process sub functions
    void processTX(const std::string& txid, unsigned int height);//parse one tx, store it, note changed addresses

    friend class Database; //so database can modify state
    friend class RangeOverflowRepairHarness; //tests/RangeOverflowReplayTest.cpp runs the start up and one transaction
    friend class ReorgHarness; //tests/ReorgRecoveryTest.cpp runs the start up and single passes

protected:
    //watchdog controls.  Protected rather than private only so the tests can drive them without
    //a live DigiByte Core - they are not part of the class's job
    unsigned int _stallWarningSeconds = 60;      //how long a single step may run before it is reported
    std::atomic<unsigned int> _stallWarnings{0}; //how many stall warnings have been printed
    void watchdogStart();
    void watchdogStop();
    void watchdogWorkingOn(const std::string& step); //what is about to happen, for the watchdog to name
    void watchdogIdle();                             //deliberately doing nothing, stay quiet

private:
public:
    /*
   ███████╗██████╗ ██████╗  ██████╗ ██████╗ ███████╗
   ██╔════╝██╔══██╗██╔══██╗██╔═══██╗██╔══██╗██╔════╝
   █████╗  ██████╔╝██████╔╝██║   ██║██████╔╝███████╗
   ██╔══╝  ██╔══██╗██╔══██╗██║   ██║██╔══██╗╚════██║
   ███████╗██║  ██║██║  ██║╚██████╔╝██║  ██║███████║
   ╚══════╝╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚═╝  ╚═╝╚══════╝
    */
    class exception : public std::exception {
    protected:
        std::string _lastErrorMessage;
        mutable std::string _fullErrorMessage;

    public:
        explicit exception(const std::string& message = "Unknown") : _lastErrorMessage(message) {}

        virtual const char* what() const noexcept override {
            _fullErrorMessage = "Chain Analyzer: " + _lastErrorMessage;
            return _fullErrorMessage.c_str();
        }
    };

    class exceptionAlreadyPruned : public exception {
    public:
        explicit exceptionAlreadyPruned()
            : exception("Already been pruned") {}
    };
};


#endif //DIGIBYTECORE_CHAINANALYZER_H
