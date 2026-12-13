//
// Created by mctrivia on 30/01/23.
//
// DigiByteCore.cpp - Implementation of the DigiByteCore JSON-RPC wrapper (see
// DigiByteCore.h). Manages the connection lifecycle to a DigiByte Core node
// (config file -> HTTP JSON-RPC client), funnels every call through the shared
// sendcommand() mutex, and implements each typed RPC method by building the
// params array and unpacking the JSON result into a DigiByteCore_Types.h struct.
// Also implements the per-block TX cache (getBlockVerbose/getRawTransaction)
// and the errorCheckAPI wrapper that maps low-level faults onto this class's
// exception types.
//

#include "DigiByteCore.h"
#include "Config.h"
#include "DigiDollar.h" // isOracleCommitmentScript() for the scriptPubKey classifier below
#include "Log.h"
#include "utils.h" // required by getrawtransaction's scriptPubKey fallback (utils::printJson)
#include <algorithm>
#include <fstream>
#include <iostream>
#include <thread>

#include <cmath>
#include <cstdlib>
#include <jsonrpccpp/client.h>
#include <jsonrpccpp/client/connectors/httpclient.h>
#include <jsoncpp/json/reader.h>
#include <jsoncpp/json/writer.h>
#include <stdexcept>
#include <string>

namespace {
    /**
     * True if a diagnostic environment variable is set (the value is not used).
     *
     * std::getenv is rejected under /sdl (C4996): it hands back a pointer into a
     * shared buffer that a later getenv/putenv on another thread can invalidate.
     * Every call site here only asks "is this set", so the race is not actually
     * reachable - but suppressing the warning globally would also hide the cases
     * where it IS reachable, which is the whole point of enabling /sdl on a binary
     * that parses attacker-supplied chain data. _dupenv_s returns a private copy
     * instead, freed immediately.
     */
    bool envFlagSet(const char* name) {
#ifdef _MSC_VER
        char* value = nullptr;
        size_t len = 0;
        if (_dupenv_s(&value, &len, name) != 0) return false;
        const bool isSet = (value != nullptr);
        std::free(value);
        return isSet;
#else
        return std::getenv(name) != nullptr;
#endif
    }
}// namespace


using jsonrpc::Client;
using jsonrpc::JSONRPC_CLIENT_V1;

/**
 * URL-encode a string for safe use in HTTP basic auth URLs.
 * Characters like /, +, =, @ in RPC passwords would otherwise
 * break the URL parsing in jsonrpc::HttpClient.
 */
static std::string urlEncode(const std::string& value) {
    std::string encoded;
    for (unsigned char c : value) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", c);
            encoded += buf;
        }
    }
    return encoded;
}

using jsonrpc::HttpClient;
using jsonrpc::JsonRpcException;

using Json::Value;
using Json::ValueIterator;
using namespace std;

mutex& DigiByteCore::getLock() {
    static mutex* m = new mutex; //intentionally leaked - see header
    return *m;
}

// Destructor: releases the JSON-RPC connection if one is open.
DigiByteCore::~DigiByteCore() {
    stopPrefetch(); // join the prefetch thread before we tear anything down
    dropConnection();
}

/**
 * Changes what config file we should use
 * @param fileName
 */
void DigiByteCore::setFileName(const std::string& fileName, bool useAssetPort) {
    //make change
    _configFileName = fileName;
    _useAssetPort = useAssetPort;

    //drop connection
    dropConnection();
}

/**
 * Creates a config file.  If file already exists it will be overwritten
 * Connection will be dropped to core if already connected
 * @param username
 * @param password
 * @param address
 * @param port
 */
void DigiByteCore::setConfig(const std::string& username, const std::string& password, const std::string& address,
                             uint port) {
    //save changes
    Config config = Config(_configFileName);
    config.setString("rpcuser", username);
    config.setString("rpcpassword", password);
    config.setString("rpcbind", address);
    config.setInteger("rpcport", port);
    config.write();
}

/**
 * Drops the connection to core. Serialized with sendcommand() via getLock() so a
 * reset can't free the client while a call is in flight on another thread.
 */
void DigiByteCore::dropConnection() {
    std::lock_guard<std::mutex> lock(getLock());
    if (httpClient != nullptr)
        httpClient.reset();
    if (client != nullptr)
        client.reset();
}

/**
 * Connects to DigiByte Core
 * Possible Errors:
 *  exceptionConfigFileMissing,
 *  exceptionCorruptConfigFile,
 *  exceptionCoreOffline,
 *  exceptionConfigFileInvalid
 */
void DigiByteCore::makeConnection() {
    //make sure don't already have a connection
    dropConnection();

    Config config = Config(_configFileName);

    //the asset port(rpcassetport) is served by the DigiAsset Core daemon(this project), which
    //normally runs locally, while rpcbind/rpcport point at the DigiByte Core node(which can be
    //remote).  They are different hosts, so the asset connection has its own rpcassetbind key
    //(defaulting to localhost) rather than reusing rpcbind.
    std::string host = _useAssetPort
                               ? config.getString("rpcassetbind", "127.0.0.1")
                               : config.getString("rpcbind", "127.0.0.1");
    int port = _useAssetPort ? config.getInteger("rpcassetport", 14024)
                             : config.getInteger("rpcport", 14022);

    //see if core is online and config if valid.  This runs against the plain endpoint so a wallet
    //that is named wrong can never be mistaken for the node being unreachable
    _baseUrl = "http://" + urlEncode(config.getString("rpcuser")) + ":" +
               urlEncode(config.getString("rpcpassword")) + "@" + host + ":" + std::to_string(port);
    _walletName.clear();
    try {
        // Diagnostic hook: set DGBCORE_DEBUG_URL=1 to print the JSON-RPC URL to stderr
        // on connect. libcurl error 6 ("couldn't resolve host") against this URL usually
        // means rpcbind, rpcuser or rpcpassword holds a character that breaks the libcurl
        // URL parser - worth seeing the exact string. Using cerr rather than Log because
        // the cli historically did not link Log.cpp.
        //
        // The URL itself is now built into _baseUrl above rather than locally: upstream's
        // rpcwallet support (7b15f61) appends /wallet/<name> to it, so it has to outlive
        // this function.
        if (envFlagSet("DGBCORE_DEBUG_URL")) {
            std::cerr << "DGBCORE_URL=" << _baseUrl << std::endl;
        }
        httpClient.reset(new jsonrpc::HttpClient(_baseUrl));
        client.reset(new jsonrpc::Client(*httpClient, jsonrpc::JSONRPC_CLIENT_V1));
        httpClient->SetTimeout(config.getInteger("rpctimeout", 50000));
        if (!_useAssetPort) getblockcount();
    } catch (DigiByteException& e) {
        dropConnection();
        if (e.getMessage() != "Failed to authenticate successfully") {
            throw exceptionCoreOffline(e.getMessage());
        }
        throw Config::exceptionConfigFileInvalid();
    }

    //the asset port is this daemon talking to itself and has no wallets, so only a connection to
    //DigiByte Core needs to say which wallet it means
    if (_useAssetPort) return;
    _walletName = selectWallet(config);
    //core's default wallet is named "" and lives at /wallet/ - only addressed that way when
    //rpcwallet="" asked for it, since the plain endpoint already means it when it is alone
    if (!_walletName.empty() || _walletNamed) {
        httpClient->SetUrl(_baseUrl + "/wallet/" + urlEncode(_walletName));
        Log::GetInstance()->addMessage("Using DigiByte Core wallet \"" + _walletName + "\"" +
                                       (_walletName.empty() ? " (the default wallet)" : ""));
    }
}

/**
 * Works out which wallet the connection should be pointed at.
 *
 * DigiByte Core serves wallet commands at /wallet/<name> and answers on the plain endpoint only
 * when zero or one wallet is loaded.  With more than one loaded every wallet command comes back
 * "Wallet file not specified" instead, which is what breaks issuing, sending and the PSP payout
 * address lookup on a node that has a second wallet open.  rpcwallet is the same option name
 * digibyte-cli uses, and the name is percent encoded the same way it encodes it.
 *
 * @param config - already loaded config file
 * @return name of the wallet to address, or empty to leave the choice to core
 */
std::string DigiByteCore::selectWallet(const Config& config) {
    Log* log = Log::GetInstance();
    std::string requested = config.getString("rpcwallet", "");
    //rpcwallet="" names core's default wallet, which really is called "".  A bare rpcwallet= never
    //reaches here (the config reader drops empty values), so the quotes are the only way to say it
    _walletNamed = !requested.empty();
    if (requested == "\"\"") requested.clear();

    //find out what core has loaded.  A core too old to know the command tells us nothing, in which
    //case we do what has always been done and take the config at its word
    std::vector<std::string> loaded;
    bool loadedKnown = false;
    try {
        Json::Value params = Json::arrayValue;
        Json::Value result = sendcommand("listwallets", params);
        if (result.isArray()) {
            loadedKnown = true;
            for (const Json::Value& name: result) loaded.push_back(name.asString());
        }
    } catch (const std::exception& e) {
        //older core, or wallet support compiled out.  Nothing to check against
    }
    std::string loadedList;
    for (const std::string& name: loaded) {
        if (!loadedList.empty()) loadedList += ", ";
        loadedList += "\"" + name + "\"";
    }

    //operator named one
    if (_walletNamed) {
        if (loadedKnown && (std::find(loaded.begin(), loaded.end(), requested) == loaded.end())) {
            log->addMessage("rpcwallet is set to \"" + requested + "\" but DigiByte Core does not have it loaded." +
                                    (loaded.empty() ? "  No wallets are loaded." : "  Loaded: " + loadedList),
                            Log::CRITICAL);
            throw Config::exceptionConfigFileInvalid("rpcwallet names a wallet DigiByte Core does not have loaded");
        }
        return requested;
    }

    //only one to pick.  Say which one anyway so loading a second wallet later can't change what
    //this connection means half way through a run
    if (loaded.size() == 1) return loaded[0];

    //core can't guess either, and would answer every wallet command with an error
    if (loaded.size() > 1) {
        log->addMessage("DigiByte Core has " + std::to_string(loaded.size()) + " wallets loaded(" + loadedList +
                                ") so it cannot tell which one to use.  Add rpcwallet=<name> to " + _configFileName +
                                " (rpcwallet=\"\" for the unnamed default wallet) or every wallet command will fail.",
                        Log::CRITICAL);
    }
    return "";
}

/**
 * Wallet the connection is pointed at.  Empty means the plain endpoint, which core resolves itself
 */
std::string DigiByteCore::getWalletName() const {
    return _walletName;
}

/**
 * Overrides the http timeout set from config.cfg's rpctimeout(ms)
 */
void DigiByteCore::setTimeout(unsigned int milliseconds) {
    if (httpClient == nullptr) throw exceptionDigiByteCoreNotConnected();
    httpClient->SetTimeout(milliseconds);
}

/**
 * Gets the name of the config file
 * @return
 */
std::string DigiByteCore::getFileName() {
    return _configFileName;
}

/**
 * Standard DigiByte Core API call error checking wrapper function.
 * On success returns results.  On failure returns helpful exceptions to allow for easy handling or trouble shooting
 *
 * Only a failure to get an answer at all means the node is offline.  When the node did answer, the
 * DigiByteException constructor has already dug the real error code and message out of the reply,
 * and both need to survive: an error like "Wallet file not specified" reported as "Core Offline"
 * sends the operator looking at connectivity while their node is perfectly healthy.
 *
 * Possible Errors:
 *  exceptionDigiByteCoreNotConnected
 *  exceptionCoreOffline
 *  exception
 *  DigiByteException - whatever the node itself said
 */
template<typename fn_t>
auto DigiByteCore::errorCheckAPI(fn_t fn) -> decltype(fn()) {
    if (httpClient == nullptr) throw exceptionDigiByteCoreNotConnected();
    try {
        return fn();
    } catch (DigiByteException& e) {
        // Upstream's classification (e3abf7f) is taken over this fork's earlier attempt,
        // which only appended the real message to a still-wrong "Core Offline" label.
        // Checking the error CODE is the correct test: a healthy node answering "unknown
        // method" or "wallet not specified" is not a connectivity problem, and reporting
        // it as one sent operators to look at the network while their node was fine.
        //could not reach the node(no route, refused, timed out)
        if (e.getCode() == Errors::ERROR_CLIENT_CONNECTOR) throw exceptionCoreOffline();

        //reached it but it would not talk to us
        if (e.getMessage() == "Failed to authenticate successfully") throw exception(e.getMessage());

        //the node answered with an error of its own
        throw;
    } catch (const std::exception& e) {
        throw exception(e.what());
    }
}

/**
 * Gets number of blocks core has synced
 * Possible Errors: See errorCheckAPI
 */
uint DigiByteCore::getBlockCount() {
    return (uint) errorCheckAPI([&] {
        return getblockcount();
    });
}

/**
 * Gets the block hash for any block height
 * Possible Errors: See errorCheckAPI
 */
std::string DigiByteCore::getBlockHash(uint height) {
    return errorCheckAPI([&] {
        return getblockhash((int) height);
    });
}

/**
 * Gets block data for any block hash
 * Possible Errors: See errorCheckAPI
 */
blockinfo_t DigiByteCore::getBlock(const std::string& hash) {
    return errorCheckAPI([&] {
        return getblock(hash);
    });
}

/**
 * Gets raw transaction data for any txid.
 * Checks prefetch cache first, falls back to RPC.
 * Possible Errors: See errorCheckAPI
 */
/**
 * Gets block with verbosity 2 — returns block data AND full transaction data.
 * All TX data is loaded into the TX cache so getRawTransaction() serves from memory.
 * This replaces N+1 RPC calls (1 getblock + N getrawtransaction) with a single call.
 */
// Parse a verbosity-2 getblock result into a blockinfo_t (header + tx-id list)
// and fill `txOut` with every transaction's full data. Pure function - touches
// no shared state - so it is safe to call from the prefetch producer thread as
// well as the main thread. This is what lets a prefetched block carry its OWN
// tx data instead of clobbering the shared _txCache.
static blockinfo_t parseVerboseBlockResult(const Value& result,
                                           std::map<std::string, getrawtransaction_t>& txOut) {
    blockinfo_t ret;
    ret.hash = result["hash"].asString();
    ret.confirmations = result["confirmations"].asInt();
    ret.size = result["size"].asInt();
    ret.strippedsize = result["strippedsize"].asInt();
    ret.weight = result["weight"].asInt();
    ret.height = result["height"].asInt();
    ret.version = result["version"].asInt();
    ret.algo = result["pow_algo_id"].asUInt();
    ret.merkleroot = result["merkleroot"].asString();
    ret.time = result["time"].asUInt();
    ret.nonce = result["nonce"].asUInt();
    ret.bits = result["bits"].asString();
    ret.difficulty = result["difficulty"].asDouble();
    ret.chainwork = result["chainwork"].asString();
    ret.previousblockhash = result["previousblockhash"].asString();
    ret.nextblockhash = result["nextblockhash"].asString();

    txOut.clear();
    for (auto it = result["tx"].begin(); it != result["tx"].end(); it++) {
        Value txVal = (*it);
        std::string txid = txVal["txid"].asString();
        ret.tx.push_back(txid);

        getrawtransaction_t tx;
        tx.hex = txVal["hex"].asString();
        tx.txid = txid;
        tx.hash = txVal["hash"].asString();
        tx.size = txVal["size"].asUInt();
        tx.vsize = txVal["vsize"].asUInt();
        tx.weight = txVal["weight"].asUInt();
        tx.version = txVal["version"].asInt();
        tx.locktime = txVal["locktime"].asInt();
        for (auto vinIt = txVal["vin"].begin(); vinIt != txVal["vin"].end(); vinIt++) {
            Value val = (*vinIt);
            vin_t input;
            input.txid = val["txid"].asString();
            input.n = val["vout"].asUInt();
            input.scriptSig.assm = val["scriptSig"]["asm"].asString();
            input.scriptSig.hex = val["scriptSig"]["hex"].asString();
            for (auto wit = val["txinwitness"].begin(); wit != val["txinwitness"].end(); wit++) {
                input.txinwitness.push_back((*wit).asString());
            }
            tx.vin.push_back(input);
        }
        for (auto voutIt = txVal["vout"].begin(); voutIt != txVal["vout"].end(); voutIt++) {
            Value val = (*voutIt);
            vout_t output;
            output.value = val["value"].asDouble();
            output.valueS = (uint64_t)round(val["value"].asDouble() * 100000000);
            output.n = val["n"].asUInt();
            output.scriptPubKey.assm = val["scriptPubKey"]["asm"].asString();
            output.scriptPubKey.hex = val["scriptPubKey"]["hex"].asString();
            output.scriptPubKey.reqSigs = val["scriptPubKey"]["reqSigs"].asInt();
            output.scriptPubKey.type = val["scriptPubKey"]["type"].asString();
            DigiByteCore::extractScriptPubKeyAddresses(val["scriptPubKey"], output.scriptPubKey.addresses);
            tx.vout.push_back(output);
        }
        tx.blockhash = ret.hash;
        tx.confirmations = ret.confirmations;
        tx.time = txVal["time"].asUInt();
        tx.blocktime = txVal["blocktime"].asUInt();

        txOut[txid] = std::move(tx);
    }
    return ret;
}

// Extract output addresses from a scriptPubKey across DigiByte Core versions.
// v7.17.x emits a plural "addresses"[]; the v8/8.22+ Bitcoin rebase emits a
// singular "address". Read both (deduped) so the indexer works on either. This
// lived inline in parseVerboseBlockResult; pulled out so it is unit-testable.
void DigiByteCore::extractScriptPubKeyAddresses(const Value& scriptPubKey, std::vector<std::string>& out) {
    normalizeScriptPubKeyAddresses(scriptPubKey, out);
}

// P02-D01 (DigiScript Phase 02.1): the single address normalizer for every typed parse path
// (verbose getblock, getrawtransaction, decoderawtransaction, gettxout).  Appends the plural
// entries then the singular one if not already present - exactly the long-standing getblock
// behaviour, so historical indexing is unchanged - and reports the shape so strict callers can
// refuse anything ambiguous.  Non-object scriptPubKeys and non-string entries are MALFORMED and
// contribute nothing.
DigiByteCore::AddressShape DigiByteCore::normalizeScriptPubKeyAddresses(const Value& scriptPubKey, std::vector<std::string>& out) {
    if (!scriptPubKey.isObject()) return AddressShape::MALFORMED;
    bool hasPlural = scriptPubKey.isMember("addresses");
    bool hasSingular = scriptPubKey.isMember("address");
    const Value& plural = scriptPubKey["addresses"];
    const Value& singular = scriptPubKey["address"];
    if ((hasPlural && !plural.isArray()) || (hasSingular && !singular.isString())) return AddressShape::MALFORMED;
    std::vector<std::string> list;
    if (hasPlural) {
        for (const Value& a: plural) {
            if (!a.isString()) return AddressShape::MALFORMED;
            list.push_back(a.asString());
        }
    }
    AddressShape shape = AddressShape::NONE;
    if (hasPlural && hasSingular) {
        shape = ((list.size() == 1) && (list[0] == singular.asString())) ? AddressShape::BOTH_CONSISTENT : AddressShape::CONFLICT;
    } else if (hasPlural) {
        shape = AddressShape::PLURAL;
    } else if (hasSingular) {
        shape = AddressShape::SINGULAR;
    }
    for (const std::string& a: list) out.push_back(a);
    if (hasSingular) {
        std::string addrStr = singular.asString();
        if (std::find(out.begin(), out.end(), addrStr) == out.end()) out.push_back(addrStr);
    }
    return shape;
}

// Test hook so parseVerboseBlockResult (file-static) can be exercised on a
// captured block fixture without a live Core connection.
blockinfo_t DigiByteCore::parseVerboseBlockForTest(const Value& result) {
    std::map<std::string, getrawtransaction_t> txOut;
    return parseVerboseBlockResult(result, txOut);
}

blockinfo_t DigiByteCore::getBlockVerbose(const string& hash) {
    return errorCheckAPI([&] {
        Value params, result;
        params.append(hash);
        params.append(2); // verbosity 2 = full TX data
        result = sendcommand("getblock", params);

        std::map<std::string, getrawtransaction_t> parsed;
        blockinfo_t ret = parseVerboseBlockResult(result, parsed);

        // Load this block's TXs into the shared cache for getRawTransaction().
        std::lock_guard<std::mutex> lock(_txCacheMutex);
        _txCache = std::move(parsed);
        return ret;
    });
}

// ---- Block prefetch pipeline -------------------------------------------------

void DigiByteCore::loadPrefetchedTxCache(std::map<std::string, getrawtransaction_t>&& txData) {
    std::lock_guard<std::mutex> lock(_txCacheMutex);
    _txCache = std::move(txData);
}

// Producer: walk the chain forward from `hash`, fetching each block (verbosity 2)
// into a self-contained PrefetchedBlock and pushing it onto a bounded queue.
// Blocks when the queue is full; stops on _pfStop, at the tip (empty
// nextblockhash), or on the first fetch error (captured into the block).
void DigiByteCore::prefetchLoop(std::string hash) {
    while (true) {
        {
            std::unique_lock<std::mutex> lk(_pfMutex);
            _pfSpaceCv.wait(lk, [&] { return _pfStop || _pfQueue.size() < _pfMaxDepth; });
            if (_pfStop) return;
        }

        PrefetchedBlock pb;
        if (hash.empty()) {
            pb.endOfChain = true;
        } else {
            try {
                pb.info = errorCheckAPI([&] {
                    Value params, result;
                    params.append(hash);
                    params.append(2);
                    result = sendcommand("getblock", params);
                    return parseVerboseBlockResult(result, pb.txData);
                });
                hash = pb.info.nextblockhash; // advance along the chain
            } catch (...) {
                pb.error = std::current_exception(); // surfaced to the consumer
            }
        }

        bool terminal = pb.endOfChain || (pb.error != nullptr);
        {
            std::lock_guard<std::mutex> lk(_pfMutex);
            _pfQueue.push_back(std::move(pb));
        }
        _pfDataCv.notify_one();
        if (terminal) return;
    }
}

void DigiByteCore::startPrefetch(const std::string& startHash) {
    stopPrefetch(); // ensure any previous producer is gone
    {
        std::lock_guard<std::mutex> lk(_pfMutex);
        _pfStop = false;
        _pfQueue.clear();
    }
    _pfThread = std::thread(&DigiByteCore::prefetchLoop, this, startHash);
}

void DigiByteCore::stopPrefetch() {
    {
        std::lock_guard<std::mutex> lk(_pfMutex);
        _pfStop = true;
    }
    _pfSpaceCv.notify_all();
    _pfDataCv.notify_all();
    if (_pfThread.joinable()) _pfThread.join();
    std::lock_guard<std::mutex> lk(_pfMutex);
    _pfQueue.clear();
    _pfStop = false;
}

bool DigiByteCore::getNextPrefetchedBlock(PrefetchedBlock& out) {
    std::unique_lock<std::mutex> lk(_pfMutex);
    _pfDataCv.wait(lk, [&] { return _pfStop || !_pfQueue.empty(); });
    if (_pfQueue.empty()) return false; // stopped with nothing pending
    out = std::move(_pfQueue.front());
    _pfQueue.pop_front();
    lk.unlock();
    _pfSpaceCv.notify_one();
    return true;
}

/**
 * Returns full transaction data for a txid. Serves from the per-block TX cache
 * (populated by getBlockVerbose) if present, removing the entry as it is
 * consumed; otherwise falls back to a verbose getrawtransaction RPC.
 * Possible Errors: See errorCheckAPI (on the fallback path)
 */
getrawtransaction_t DigiByteCore::getRawTransaction(const string& txid) {
    {
        std::lock_guard<std::mutex> lock(_txCacheMutex);
        auto it = _txCache.find(txid);
        if (it != _txCache.end()) {
            getrawtransaction_t result = std::move(it->second);
            _txCache.erase(it);
            return result;
        }
    }
    return errorCheckAPI([&] {
        return getrawtransaction(txid, true);
    });
}

/**
 * Load prefetched TX data into the cache for the current block being processed.
 */
// Prefetch infrastructure removed — getBlockVerbose replaces it

// errorCheckAPI-wrapped listunspent (see the lower-level listunspent below).
vector<unspenttxout_t> DigiByteCore::listUnspent(int minconf, int maxconf, const vector<string>& addresses) {
    return errorCheckAPI([&] {
        return listunspent(minconf,maxconf,addresses);
    });
}


/**
 * errorCheckAPI-wrapped getaddressinfo: calls the RPC and unpacks scriptPubKey,
 * ownership/script/witness flags, and labels into a getaddressinfo_t.
 */
getaddressinfo_t DigiByteCore::getAddressInfo(const string& address) {
    return errorCheckAPI([&] {
        //get results from wallet
        Json::Value params=Json::arrayValue;
        params.append(Json::Value(address));
        Json::Value walletResult= sendcommand("getaddressinfo",params);

        //populate struct
        getaddressinfo_t result;
        result.address=address;
        result.scriptPubKey=walletResult["scriptPubKey"].asString();
        result.ismine=walletResult["ismine"].asBool();
        result.iswatchonly=walletResult["iswatchonly"].asBool();
        result.isscript=walletResult["isscript"].asBool();
        result.iswitness=walletResult["iswitness"].asBool();
        for (const auto& label:walletResult["labels"]) {
            result.labels.emplace_back(label.asString());
        }
        return result;
    });
}



/**
 * Core call primitive: sends one JSON-RPC method+params to DigiByte Core and
 * returns the raw JSON result. Serialized via _mutex so only one call runs at
 * a time. Updates the profiling counters. A jsonrpccpp failure is rethrown as a
 * DigiByteException carrying the code and message.
 */
Value DigiByteCore::sendcommand(const string& command, const Value& params) {
    Value result;
    std::chrono::steady_clock::time_point _creationTime=std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(getLock()); //we can only run one at a time or bad things happen
    _runCount++; //inside the lock: the prefetch thread can call this concurrently
    try {
        result = client->CallMethod(command, params);

        auto duration = std::chrono::steady_clock::now() - _creationTime;
        _runTime+=std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    } catch (JsonRpcException& e) {
        DigiByteException err(e.GetCode(), e.GetMessage());
        auto duration = std::chrono::steady_clock::now() - _creationTime;
        _runTime+=std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
        throw err;
    }

    return result;
}


/**
 * REV-09 (DigiScript Phase 02.1): the same JSON-RPC call as sendcommand, but the response text is
 * returned unparsed, so a strict caller can read Core's decimal amounts exactly instead of
 * through a double.  Core errors are still turned into DigiByteException.
 */
std::string DigiByteCore::sendcommandRaw(const std::string& command, const Json::Value& params) {
    Json::Value request(Json::objectValue);
    request["jsonrpc"] = "2.0";
    request["id"] = 1;
    request["method"] = command;
    request["params"] = params;
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    const std::string body = Json::writeString(writer, request);
    std::string response;
    {
        std::lock_guard<std::mutex> lock(getLock());
        if (httpClient == nullptr) throw exceptionDigiByteCoreNotConnected();
        _runCount++;
        try {
            httpClient->SendRPCMessage(body, response);
        } catch (JsonRpcException& e) {
            //a non-2xx answer carries Core's error object in the body
            response = e.GetMessage();
            Json::Value parsed;
            Json::Reader reader;
            if (!reader.parse(response, parsed) || !parsed.isObject() || !parsed["error"].isObject()) {
                throw DigiByteException(e.GetCode(), e.GetMessage());
            }
        }
    }
    Json::Value parsed;
    Json::Reader reader;
    if (!reader.parse(response, parsed) || !parsed.isObject()) throw DigiByteException(-32700, "unparsable response from DigiByte Core");
    if (parsed.isMember("error") && !parsed["error"].isNull()) {
        throw DigiByteException(parsed["error"]["code"].asInt(), parsed["error"]["message"].asString());
    }
    return response;
}

string DigiByteCore::IntegerToString(int num) {
    std::ostringstream ss;
    ss << num;
    return ss.str();
}

// Formats an amount as a fixed 8-decimal string (DigiByte's precision), the
// form Core expects for amounts passed as strings.
std::string DigiByteCore::RoundDouble(double num) {
    std::ostringstream ss;
    ss.precision(8);

    ss << std::fixed << num;
    return ss.str();
}


/* === General functions === */
// Calls getinfo and unpacks the node/wallet summary into a getinfo_t.
getinfo_t DigiByteCore::getinfo() {
    string command = "getinfo";
    Value params, result;
    getinfo_t ret;
    result = sendcommand(command, params);

    ret.version = result["version"].asInt();
    ret.protocolversion = result["protocolversion"].asInt();
    ret.walletversion = result["walletversion"].asInt();
    ret.balance = result["balance"].asDouble();
    ret.blocks = result["blocks"].asInt();
    ret.timeoffset = result["timeoffset"].asInt();
    ret.connections = result["connections"].asInt();
    ret.proxy = result["proxy"].asString();
    ret.difficulty = result["difficulty"].asDouble();
    ret.testnet = result["testnet"].asBool();
    ret.keypoololdest = result["keypoololdest"].asInt();
    ret.keypoolsize = result["keypoolsize"].asInt();
    ret.paytxfee = result["paytxfee"].asDouble();
    ret.unlocked_until = result["unlocked_until"].asInt();
    ret.errors = result["errors"].asString();

    return ret;
}

void DigiByteCore::stop() {
    string command = "stop";
    Value params;
    sendcommand(command, params);
}

/* === Node functions === */
// Adds/removes/one-try-connects a peer. `comm` must be "add", "remove", or
// "onetry"; any other value throws std::runtime_error before the RPC is sent.
void DigiByteCore::addnode(const string& node, const string& comm) {

    if (!(comm == "add" || comm == "remove" || comm == "onetry")) {
        throw std::runtime_error("Incorrect addnode parameter: " + comm);
    }

    string command = "addnode";
    Value params;
    params.append(node);
    params.append(comm);
    sendcommand(command, params);
}

// getaddednodeinfo for all added nodes. When dns is true, resolved addresses
// and connection state are also populated per node.
vector<nodeinfo_t> DigiByteCore::getaddednodeinfo(bool dns) {
    string command = "getaddednodeinfo";
    Value params, result;
    vector<nodeinfo_t> ret;

    params.append(dns);
    result = sendcommand(command, params);

    for (ValueIterator it1 = result.begin(); it1 != result.end(); it1++) {
        Value val1 = (*it1);
        nodeinfo_t node;

        node.addednode = val1["addednode"].asString();

        if (dns) {
            node.connected = val1["connected"].asBool();

            for (ValueIterator it2 = val1["addresses"].begin(); it2 != val1["addresses"].end(); it2++) {
                Value val2 = (*it2);
                netaddress_t net;

                net.address = val2["address"].asString();

                //TODO: Bug in here. Always shows true instead of false.
                net.connected = val2["connected"].asString();

                node.addresses.push_back(net);
            }
        }
        ret.push_back(node);
    }

    return ret;
}

// getaddednodeinfo restricted to a single added node (see the overload above).
vector<nodeinfo_t> DigiByteCore::getaddednodeinfo(bool dns, const std::string& node) {
    string command = "getaddednodeinfo";
    Value params, result;
    vector<nodeinfo_t> ret;

    params.append(dns);
    params.append(node);
    result = sendcommand(command, params);

    for (ValueIterator it1 = result.begin(); it1 != result.end(); it1++) {
        Value val1 = (*it1);
        nodeinfo_t node;

        node.addednode = val1["addednode"].asString();

        if (dns) {
            node.connected = val1["connected"].asBool();

            for (ValueIterator it2 = val1["addresses"].begin(); it2 != val1["addresses"].end(); it2++) {
                Value val2 = (*it2);
                netaddress_t net;

                net.address = val2["address"].asString();
                net.connected = val2["connected"].asString();

                node.addresses.push_back(net);
            }
        }

        ret.push_back(node);
    }

    return ret;
}

int DigiByteCore::getconnectioncount() {
    string command = "getconnectioncount";
    Value params, result;
    result = sendcommand(command, params);

    return result.asInt();
}

vector<peerinfo_t> DigiByteCore::getpeerinfo() {
    string command = "getpeerinfo";
    Value params, result;
    vector<peerinfo_t> ret;
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        peerinfo_t peer;

        peer.addr = val["addr"].asString();
        peer.services = val["services"].asString();
        peer.lastsend = val["lastsend"].asInt();
        peer.lastrecv = val["lastrecv"].asInt();
        peer.bytessent = val["bytessent"].asInt();
        peer.bytesrecv = val["bytesrecv"].asInt();
        peer.conntime = val["conntime"].asInt();
        peer.pingtime = val["pingtime"].asDouble();
        peer.version = val["version"].asInt();
        peer.subver = val["subver"].asString();
        peer.inbound = val["inbound"].asBool();
        peer.startingheight = val["startingheight"].asInt();
        peer.banscore = val["banscore"].asInt();

        ret.push_back(peer);
    }

    return ret;
}

/* === Wallet functions === */
void DigiByteCore::backupwallet(const string& destination) {
    string command = "backupwallet";
    Value params;
    params.append(destination);
    sendcommand(command, params);
}

string DigiByteCore::encryptwallet(const string& passphrase) {
    string command = "encryptwallet";
    Value params, result;
    params.append(passphrase);
    result = sendcommand(command, params);
    return result.asString();
}

void DigiByteCore::walletlock() {
    string command = "walletlock";
    Value params;
    sendcommand(command, params);
}

void DigiByteCore::walletpassphrase(const string& passphrase, int timeout) {
    string command = "walletpassphrase";
    Value params;
    params.append(passphrase);
    params.append(timeout);
    sendcommand(command, params);
}

void DigiByteCore::walletpassphrasechange(const string& oldpassphrase, const string& newpassphrase) {
    string command = "walletpassphrasechange";
    Value params;
    params.append(oldpassphrase);
    params.append(newpassphrase);
    sendcommand(command, params);
}

string DigiByteCore::dumpprivkey(const string& digibyteaddress) {
    string command = "dumpprivkey";
    Value params, result;
    params.append(digibyteaddress);
    result = sendcommand(command, params);
    return result.asString();
}

void DigiByteCore::importprivkey(const string& digibyteprivkey) {
    string command = "importprivkey";
    Value params;
    params.append(digibyteprivkey);
    sendcommand(command, params);
}

void DigiByteCore::importprivkey(const string& digibyteprivkey, const string& label, bool rescan) {
    string command = "importprivkey";
    Value params;
    params.append(digibyteprivkey);
    params.append(label);
    params.append(rescan);
    sendcommand(command, params);
}

void DigiByteCore::importaddress(const string& address, const string& account, bool rescan) {
    string command = "importaddress";
    Value params, result;
    params.append(address);
    params.append(account);
    params.append(rescan);
    sendcommand(command, params);
}

string DigiByteCore::addmultisigaddress(int nrequired, const vector<string>& keys) {
    string command = "addmultisigaddress";
    Value params, result;

    Value arrParam(Json::arrayValue);
    for (vector<string>::const_iterator it = keys.begin(); it != keys.end(); it++) {
        arrParam.append(*it);
    }

    params.append(nrequired);
    params.append(arrParam);
    result = sendcommand(command, params);
    return result.asString();
}

string DigiByteCore::addmultisigaddress(int nrequired, const vector<string>& keys, const string& account) {
    string command = "addmultisigaddress";
    Value params, result;
    params.append(nrequired);

    Value arrParam(Json::arrayValue);
    for (vector<string>::const_iterator it = keys.begin(); it != keys.end(); it++) {
        arrParam.append(*it);
    }

    params.append(arrParam);
    params.append(account);
    result = sendcommand(command, params);
    return result.asString();
}

multisig_t DigiByteCore::createmultisig(int nrequired, const vector<string>& keys) {
    string command = "createmultisig";
    Value params, result;
    multisig_t ret;
    params.append(nrequired);

    Value arrParam(Json::arrayValue);
    for (vector<string>::const_iterator it = keys.begin(); it != keys.end(); it++) {
        arrParam.append(*it);
    }

    params.append(arrParam);
    result = sendcommand(command, params);

    ret.address = result["address"].asString();
    ret.redeemScript = result["redeemScript"].asString();

    return ret;
}

// Requests a new wallet address, mapping the AddressTypes enum to Core's
// address-type strings ("legacy" / "p2sh-segwit" / "bech32").
string DigiByteCore::getnewaddress(const string& label, AddressTypes type) {
    string typeStr;
    switch (type) {
        case LEGACY:
            typeStr = "legacy";
            break;

        case SEGWIT:
            typeStr = "p2sh-segwit";
            break;

        case BECH32:
            typeStr = "bech32";
            break;
    }
    string command = "getnewaddress";
    Value params, result;
    params.append(label);
    params.append(typeStr);
    result = sendcommand(command, params);
    return result.asString();
}

validateaddress_t DigiByteCore::validateaddress(const string& digibyteaddress) {
    string command = "validateaddress";
    Value params, result;
    validateaddress_t ret;

    params.append(digibyteaddress);
    result = sendcommand(command, params);

    ret.isvalid = result["isvalid"].asBool();
    ret.address = result["address"].asString();
    ret.ismine = result["ismine"].asBool();
    ret.isscript = result["isscript"].asBool();
    ret.pubkey = result["pubkey"].asString();
    ret.iscompressed = result["iscompressed"].asBool();

    return ret;
}

void DigiByteCore::keypoolrefill() {
    string command = "keypoolrefill";
    Value params;
    sendcommand(command, params);
}

bool DigiByteCore::settxfee(double amount) {
    string command = "settxfee";
    Value params, result;
    params.append(RoundDouble(amount));
    result = sendcommand(command, params);
    return result.asBool();
}

double DigiByteCore::estimatefee(int blocks) {
    string command = "estimatefee";
    Value params, result;
    params.append(blocks);
    result = sendcommand(command, params);
    return result.asDouble();
}

string DigiByteCore::signmessage(const std::string& digibyteaddress, const std::string& message) {
    string command = "signmessage";
    Value params, result;
    params.append(digibyteaddress);
    params.append(message);
    result = sendcommand(command, params);
    return result.asString();
}

bool DigiByteCore::verifymessage(const std::string& digibyteaddress, const std::string& signature,
                                 const std::string& message) {
    string command = "verifymessage";
    Value params, result;
    params.append(digibyteaddress);
    params.append(signature);
    params.append(message);
    result = sendcommand(command, params);
    return result.asBool();
}

/* === Accounting === */
double DigiByteCore::getbalance() {
    string command = "getbalance";
    Value params, result;
    result = sendcommand(command, params);

    return result.asDouble();
}

double DigiByteCore::getbalance(const string& account, int minconf, bool includewatchonly) {
    string command = "getbalance";
    Value params, result;
    params.append(account);
    params.append(minconf);
    params.append(includewatchonly);
    result = sendcommand(command, params);

    return result.asDouble();
}

double DigiByteCore::getunconfirmedbalance() {
    string command = "getunconfirmedbalance";
    Value params, result;
    result = sendcommand(command, params);

    return result.asDouble();
}

double DigiByteCore::getreceivedbyaccount(const string& account, int minconf) {
    string command = "getreceivedbyaccount";
    Value params, result;
    params.append(account);
    params.append(minconf);
    result = sendcommand(command, params);

    return result.asDouble();
}

double DigiByteCore::getreceivedbyaddress(const string& digibyteaddress, int minconf) {
    string command = "getreceivedbyaddress";
    Value params, result;
    params.append(digibyteaddress);
    params.append(minconf);
    result = sendcommand(command, params);

    return result.asDouble();
}

vector<accountinfo_t> DigiByteCore::listreceivedbyaccount(int minconf, bool includeempty) {
    string command = "listreceivedbyaccount";
    Value params, result;
    vector<accountinfo_t> ret;

    params.append(minconf);
    params.append(includeempty);
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        accountinfo_t acct;
        acct.account = val["account"].asString();
        acct.amount = val["amount"].asDouble();
        acct.confirmations = val["confirmations"].asInt();

        ret.push_back(acct);
    }

    return ret;
}

vector<addressinfo_t> DigiByteCore::listreceivedbyaddress(int minconf, bool includeempty) {
    string command = "listreceivedbyaddress";
    Value params, result;
    vector<addressinfo_t> ret;

    params.append(minconf);
    params.append(includeempty);
    result = sendcommand(command, params);

    for (ValueIterator it1 = result.begin(); it1 != result.end(); it1++) {
        Value val = (*it1);
        addressinfo_t addr;
        addr.address = val["address"].asString();
        addr.account = val["account"].asString();
        addr.amount = val["amount"].asDouble();
        addr.confirmations = val["confirmations"].asInt();

        for (ValueIterator it2 = val["txids"].begin(); it2 != val["txids"].end(); it2++) {
            addr.txids.push_back((*it2).asString());
        }

        ret.push_back(addr);
    }

    return ret;
}

// gettransaction for a wallet txid (watch=true includes watch-only). Unpacks
// totals, block context, timestamps, the per-detail breakdown, and raw hex.
gettransaction_t DigiByteCore::gettransaction(const string& tx, bool watch) {
    string command = "gettransaction";
    Value params, result;
    gettransaction_t ret;
    params.append(tx);
    params.append(watch);
    result = sendcommand(command, params);

    ret.amount = result["amount"].asDouble();
    ret.fee = result["fee"].asDouble();
    ret.confirmations = result["confirmations"].asInt();
    ret.blockhash = result["blockhash"].asString();
    ret.blockindex = result["blockindex"].asInt();
    ret.blocktime = result["blocktime"].asInt();
    ret.txid = result["txid"].asString();

    for (ValueIterator it = result["walletconflicts"].begin();
         it != result["walletconflicts"].end(); it++) {
        ret.walletconflicts.push_back((*it).asString());
    }

    ret.time = result["time"].asInt();
    ret.timereceived = result["timereceived"].asInt();

    for (ValueIterator it = result["details"].begin();
         it != result["details"].end(); it++) {
        Value val = (*it);
        transactiondetails_t tmp;
        tmp.account = val["account"].asString();
        tmp.address = val["address"].asString();
        tmp.category = val["category"].asString();
        tmp.amount = val["amount"].asDouble();
        tmp.vout = val["vout"].asInt();
        tmp.fee = val["fee"].asDouble();

        ret.details.push_back(tmp);
    }

    ret.hex = result["hex"].asString();

    return ret;
}

vector<transactioninfo_t> DigiByteCore::listtransactions() {
    string command = "listtransactions";
    Value params, result;
    vector<transactioninfo_t> ret;

    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        transactioninfo_t tmp;

        tmp.account = val["account"].asString();
        tmp.address = val["address"].asString();
        tmp.category = val["category"].asString();
        tmp.amount = val["amount"].asDouble();
        tmp.confirmations = val["confirmations"].asInt();
        tmp.blockhash = val["blockhash"].asString();
        tmp.blockindex = val["blockindex"].asInt();
        tmp.blocktime = val["blocktime"].asInt();
        tmp.txid = val["txid"].asString();

        for (ValueIterator it2 = val["walletconflicts"].begin();
             it2 != val["walletconflicts"].end(); it2++) {
            tmp.walletconflicts.push_back((*it2).asString());
        }

        tmp.time = val["time"].asInt();
        tmp.timereceived = val["timereceived"].asInt();

        ret.push_back(tmp);
    }

    return ret;
}

vector<transactioninfo_t> DigiByteCore::listtransactions(const string& account, int count, int from) {
    string command = "listtransactions";
    Value params, result;
    vector<transactioninfo_t> ret;

    params.append(account);
    params.append(count);
    params.append(from);
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        transactioninfo_t tmp;

        tmp.account = val["account"].asString();
        tmp.address = val["address"].asString();
        tmp.category = val["category"].asString();
        tmp.amount = val["amount"].asDouble();
        tmp.confirmations = val["confirmations"].asInt();
        tmp.blockhash = val["blockhash"].asString();
        tmp.blockindex = val["blockindex"].asInt();
        tmp.blocktime = val["blocktime"].asInt();
        tmp.txid = val["txid"].asString();

        for (ValueIterator it2 = val["walletconflicts"].begin();
             it2 != val["walletconflicts"].end(); it2++) {
            tmp.walletconflicts.push_back((*it2).asString());
        }

        tmp.time = val["time"].asInt();
        tmp.timereceived = val["timereceived"].asInt();

        ret.push_back(tmp);
    }

    return ret;
}


vector<std::string> DigiByteCore::getaddressesbylabel(const string& label, const string& type) {
    string command = "getaddressesbylabel";
    Value params, result;
    vector<string> ret;

    params.append(label);
    result = sendcommand(command, params);

    // Iterate through the result object
    for (Json::ValueIterator it = result.begin(); it != result.end(); ++it) {
        // Check if the address matches the specified type, if type is not empty
        if (type.empty() || it->get("purpose", "").asString() == type) {
            ret.push_back(it.key().asString());
        }
    }

    return ret;
}

std::vector<std::string> DigiByteCore::listlabels(const std::string& purpose) {
    string command = "listlabels";
    Value params, result;
    Value account, amount;
    vector<string> ret;

    params.append(purpose);
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        ;
        ret.push_back(val.asString());
    }

    return ret;
}

// listaddressgroupings: returns groups of addresses believed to share
// ownership. Each inner array is [address, balance, account?]; the account
// element is optional and defaults to "" when absent.
vector<vector<addressgrouping_t>> DigiByteCore::listaddressgroupings() {
    string command = "listaddressgroupings";
    Value params, result;
    vector<vector<addressgrouping_t>> ret;
    result = sendcommand(command, params);

    for (ValueIterator it1 = result.begin(); it1 != result.end(); it1++) {
        Value val1 = (*it1);
        vector<addressgrouping_t> tmp1;

        for (ValueIterator it2 = val1.begin(); it2 != val1.end(); it2++) {
            Value val2 = (*it2);
            addressgrouping_t tmp2;

            tmp2.address = val2.operator[]((uint) 0).asString();
            tmp2.balance = val2.operator[]((uint) 1).asDouble();
            tmp2.account = (val2.isValidIndex(2) ? val2.operator[]((uint) 2).asString() : "");
            tmp1.push_back(tmp2);
        }

        ret.push_back(tmp1);
    }

    return ret;
}

string DigiByteCore::sendtoaddress(const string& digibyteaddress, double amount) {
    string command = "sendtoaddress";
    Value params, result;

    params.append(digibyteaddress);
    params.append(RoundDouble(amount));

    result = sendcommand(command, params);
    return result.asString();
}

string DigiByteCore::sendtoaddress(const string& digibyteaddress, double amount, const string& comment,
                                   const string& comment_to) {
    string command = "sendtoaddress";
    Value params, result;

    params.append(digibyteaddress);
    params.append(RoundDouble(amount));
    params.append(comment);
    params.append(comment_to);

    result = sendcommand(command, params);
    return result.asString();
}

string DigiByteCore::sendfrom(const string& fromaccount, const string& todigibyteaddress, double amount) {
    string command = "sendfrom";
    Value params, result;

    params.append(fromaccount);
    params.append(todigibyteaddress);
    params.append(RoundDouble(amount));

    result = sendcommand(command, params);
    return result.asString();
}

string
DigiByteCore::sendfrom(const string& fromaccount, const string& todigibyteaddress, double amount, const string& comment,
                       const string& comment_to, int minconf) {
    string command = "sendfrom";
    Value params, result;

    params.append(fromaccount);
    params.append(todigibyteaddress);
    params.append(RoundDouble(amount));
    params.append(minconf);
    params.append(comment);
    params.append(comment_to);

    result = sendcommand(command, params);
    return result.asString();
}

string DigiByteCore::sendmany(const string& fromaccount, const map<string, double>& amounts) {
    string command = "sendmany";
    Value params, result;

    params.append(fromaccount);

    Value obj(Json::objectValue);
    for (map<string, double>::const_iterator it = amounts.begin(); it != amounts.end(); it++) {
        obj[(*it).first] = RoundDouble((*it).second);
    }

    params.append(obj);

    result = sendcommand(command, params);
    return result.asString();
}

string DigiByteCore::sendmany(const string& fromaccount, const map<string, double>& amounts, const string comment,
                              int minconf) {
    string command = "sendmany";
    Value params, result;

    params.append(fromaccount);

    Value obj(Json::objectValue);
    for (map<string, double>::const_iterator it = amounts.begin(); it != amounts.end(); it++) {
        obj[(*it).first] = RoundDouble((*it).second);
    }

    params.append(obj);
    params.append(minconf);
    params.append(comment);

    result = sendcommand(command, params);
    return result.asString();
}

// listunspent: wallet UTXOs between minconf and maxconf confirmations. If
// `addresses` is non-empty it is passed as the RPC's address filter; each
// result row is unpacked into an unspenttxout_t.
vector<unspenttxout_t> DigiByteCore::listunspent(int minconf, int maxconf, const vector<string>& addresses) {
    string command = "listunspent";
    Value params, result;
    vector<unspenttxout_t> ret;

    params.append(minconf);
    params.append(maxconf);
    if (!addresses.empty()) {
        Json::Value addressList=Json::arrayValue;
        for (const auto& address : addresses) {
            addressList.append(address); // Append each string to the Json array
        }
        params.append(addressList);
    }
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        unspenttxout_t tmp;

        tmp.txid = val["txid"].asString();
        tmp.n = val["vout"].asUInt();
        tmp.address = val["address"].asString();
        tmp.account = val["account"].asString();
        tmp.scriptPubKey = val["scriptPubKey"].asString();
        tmp.amount = val["amount"].asDouble();
        tmp.confirmations = val["confirmations"].asInt();

        ret.push_back(tmp);
    }

    return ret;
}

vector<txout_t> DigiByteCore::listlockunspent() {
    string command = "listlockunspent";
    Value params, result;
    vector<txout_t> ret;
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        Value val = (*it);
        txout_t tmp;

        tmp.txid = val["txid"].asString();
        tmp.n = val["vout"].asUInt();
        ret.push_back(tmp);
    }

    return ret;
}

bool DigiByteCore::lockunspent(bool unlock, const vector<txout_t>& outputs) {
    string command = "lockunspent";
    Value params, result;

    Value vec(Json::arrayValue);
    for (vector<txout_t>::const_iterator it = outputs.begin(); it != outputs.end(); it++) {
        Value val;
        txout_t tmp = (*it);

        val["txid"] = tmp.txid;
        val["vout"] = tmp.n;
        vec.append(val);
    }

    params.append(unlock);
    params.append(vec);
    result = sendcommand(command, params);

    return result.asBool();
}

/* === Mining functions === */
string DigiByteCore::getbestblockhash() {
    string command = "getbestblockhash";
    Value params, result;
    result = sendcommand(command, params);

    return result.asString();
}

string DigiByteCore::getblockhash(int blocknumber) {
    string command = "getblockhash";
    Value params, result;
    params.append(blocknumber);
    result = sendcommand(command, params);

    return result.asString();
}

// getblock (default verbosity): fills a blockinfo_t including DigiByte's
// pow_algo_id and the list of txids (hashes only, not full TX data).
blockinfo_t DigiByteCore::getblock(const string& blockhash) {
    string command = "getblock";
    Value params, result;
    blockinfo_t ret;

    params.append(blockhash);
    result = sendcommand(command, params);

    ret.hash = result["hash"].asString();
    ret.confirmations = result["confirmations"].asInt();
    ret.size = result["size"].asInt();
    ret.strippedsize = result["strippedsize"].asInt();
    ret.weight = result["weight"].asInt();
    ret.height = result["height"].asInt();
    ret.version = result["version"].asInt();
    ret.algo = result["pow_algo_id"].asUInt();
    ret.merkleroot = result["merkleroot"].asString();

    for (ValueIterator it = result["tx"].begin(); it != result["tx"].end(); it++) {
        ret.tx.push_back((*it).asString());
    }

    ret.time = result["time"].asUInt();
    ret.nonce = result["nonce"].asUInt();
    ret.bits = result["bits"].asString();
    ret.difficulty = result["difficulty"].asDouble();
    ret.chainwork = result["chainwork"].asString();
    ret.previousblockhash = result["previousblockhash"].asString();
    ret.nextblockhash = result["nextblockhash"].asString();

    return ret;
}

int DigiByteCore::getblockcount() {
    string command = "getblockcount";
    Value params, result;
    result = sendcommand(command, params);

    return result.asInt();
}

void DigiByteCore::setgenerate(bool generate, int genproclimit) {
    string command = "setgenerate";
    Value params;
    params.append(generate);
    params.append(genproclimit);
    sendcommand(command, params);
}

bool DigiByteCore::getgenerate() {
    string command = "getgenerate";
    Value params, result;
    result = sendcommand(command, params);

    return result.asBool();
}

double DigiByteCore::getdifficulty() {
    string command = "getdifficulty";
    Value params, result;
    result = sendcommand(command, params);

    return result.asDouble();
}

mininginfo_t DigiByteCore::getmininginfo() {
    string command = "getmininginfo";
    Value params, result;
    mininginfo_t ret;

    result = sendcommand(command, params);

    ret.blocks = result["blocks"].asInt();
    ret.currentblocksize = result["currentblocksize"].asInt();
    ret.currentblocktx = result["currentblocktx"].asInt();
    ret.difficulty = result["difficulty"].asDouble();
    ret.errors = result["errors"].asString();
    ret.genproclimit = result["genproclimit"].asInt();
    ret.networkhashps = result["networkhashps"].asDouble();
    ret.pooledtx = result["pooledtx"].asInt();
    ret.testnet = result["testnet"].asBool();
    ret.generate = result["generate"].asBool();
    ret.hashespersec = result["hashespersec"].asInt();

    return ret;
}


// listsinceblock: wallet transactions since the given block (empty = all),
// plus the lastblock hash, filtered by target_confirmations.
txsinceblock_t DigiByteCore::listsinceblock(const string& blockhash, int target_confirmations) {
    string command = "listsinceblock";
    Value params, result;
    txsinceblock_t ret;

    params.append(blockhash);
    params.append(target_confirmations);
    result = sendcommand(command, params);

    for (ValueIterator it = result["transactions"].begin(); it != result["transactions"].end(); it++) {
        Value val = (*it);
        transactioninfo_t tmp;

        tmp.account = val["account"].asString();
        tmp.address = val["address"].asString();
        tmp.category = val["category"].asString();
        tmp.amount = val["amount"].asDouble();
        tmp.confirmations = val["confirmations"].asInt();
        tmp.blockhash = val["blockhash"].asString();
        tmp.blockindex = val["blockindex"].asInt();
        tmp.blocktime = val["blocktime"].asInt();
        tmp.txid = val["txid"].asString();

        for (ValueIterator it2 = val["walletconflicts"].begin();
             it2 != val["walletconflicts"].end(); it2++) {
            tmp.walletconflicts.push_back((*it2).asString());
        }

        tmp.time = val["time"].asInt();
        tmp.timereceived = val["timereceived"].asInt();

        ret.transactions.push_back(tmp);
    }

    ret.lastblock = result["lastblock"].asString();

    return ret;
}


/* === Raw transaction calls === */
/**
 * getrawtransaction. With verbose=false only the raw hex is returned. With
 * verbose=true the full decoded transaction is populated (vin/vout, scripts,
 * block context). Output values are stored both as DGB and as sats (rounded
 * from the double). Any bare scriptPubKey "address" field is merged into the
 * addresses list if not already present.
 */
getrawtransaction_t DigiByteCore::getrawtransaction(const string& txid, bool verbose) {
    string command = "getrawtransaction";
    Value params, result;
    getrawtransaction_t ret;

    params.append(txid);
    params.append(verbose);
    result = sendcommand(command, params);

    ret.hex = (!verbose ? result.asString() : result["hex"].asString());

    if (verbose) {
        ret.txid = result["txid"].asString();
        ret.hash = result["hash"].asString();
        ret.size = result["size"].asUInt();
        ret.vsize = result["vsize"].asUInt();
        ret.weight = result["weight"].asUInt();
        ret.version = result["version"].asInt();
        ret.locktime = result["locktime"].asInt();
        for (ValueIterator it = result["vin"].begin(); it != result["vin"].end();
             it++) {
            Value val = (*it);
            vin_t input;
            input.txid = val["txid"].asString();
            input.n = val["vout"].asUInt();
            input.scriptSig.assm = val["scriptSig"]["asm"].asString();
            input.scriptSig.hex = val["scriptSig"]["hex"].asString();
            for (ValueIterator it3 = val["txinwitness"].begin(); it3 != val["txinwitness"].end(); it3++) {
                input.txinwitness.push_back((*it3).asString());
            }
            ret.vin.push_back(input);
        }

        for (ValueIterator it = result["vout"].begin(); it != result["vout"].end(); it++) {
            Value val = (*it);
            vout_t output;

            output.value = val["value"].asDouble();
            output.valueS = (uint64_t) round(val["value"].asDouble() * 100000000); //todo temp fix
                                                                                   //            output.valueS= _dgbToSat(val["value"].asString());
            output.n = val["n"].asUInt();
            output.scriptPubKey.assm = val["scriptPubKey"]["asm"].asString();
            output.scriptPubKey.hex = val["scriptPubKey"]["hex"].asString();
            output.scriptPubKey.reqSigs = val["scriptPubKey"]["reqSigs"].asInt();

            output.scriptPubKey.type = val["scriptPubKey"]["type"].asString();
            AddressShape shape = normalizeScriptPubKeyAddresses(val["scriptPubKey"], output.scriptPubKey.addresses);
            if (shape != AddressShape::NONE) {
                //v7 plural, v8+ singular (P02-D01: one shared normalizer for every parse path)
                if (shape == AddressShape::PLURAL) {
                    _walletVersion = v7;
                } else if (shape == AddressShape::SINGULAR) {
                    _walletVersion = v8;
                }
            } else {
                {
                    string hex=val["scriptPubKey"]["hex"].asString();
                    string type =val["scriptPubKey"]["type"].asString();
                    if (type=="pubkey") {
                        // remove the leading size value and trailing 0xac
                        if (hex.size() >= 4) {
                            output.scriptPubKey.addresses.push_back(hex.substr(2, hex.size() - 4));
                        }
                    } else if (type=="multisig") {
                        // split the ASM into tokens
                        std::istringstream iss(val["scriptPubKey"]["asm"].asString());
                        std::vector<std::string> parts;
                        std::string tok;
                        while (iss >> tok) parts.push_back(tok);

                        // Expected: [ m, pub1, ..., pubN, n, "OP_CHECKMULTISIG" ]. Chain
                        // data is attacker-influenceable, so a malformed asm must NOT
                        // crash the analyzer: guard the size, clamp n to the pubkeys
                        // actually present (parts[1..size-3]), and don't let stoul throw.
                        if (parts.size() >= 3) {
                            try {
                                output.scriptPubKey.reqSigs = std::stoul(parts[0]);      // required sigs (m)
                                unsigned int n = std::stoul(parts[parts.size() - 2]);    // claimed pubkey count
                                size_t maxPub = parts.size() - 3;                        // pubkeys are parts[1..size-3]
                                for (unsigned int i = 1; i <= n && i <= maxPub; ++i) {
                                    output.scriptPubKey.addresses.push_back(parts[i]);
                                }
                            } catch (const std::exception&) {
                                // non-numeric m/n - skip this malformed multisig output
                            }
                        }
                    } else if (type=="nulldata") {
                        //do nothing
                    } else if (type=="nonstandard") {
                        //Since DigiDollar activated, the miner that closes an oracle epoch adds a
                        //price commitment to the coinbase:  OP_RETURN OP_ORACLE <0x03> <bundle>.
                        //OP_ORACLE (0xbf) is not push only so Solver() reports "nonstandard"
                        //rather than "nulldata".  It is an unspendable data carrier with no
                        //address and no value, so relabel it and move on - roughly two thirds of
                        //blocks carry one and logging each would drown out real errors.
                        if (DigiDollar::isOracleCommitmentScript(hex)) {
                            output.scriptPubKey.type = "oracle";
                        } else if (envFlagSet("DGBCORE_DEBUG_SCRIPTS")) {
                            //Genuinely unexpected now that oracle commitments are classified.
                            //Upstream prints this unconditionally; this fork keeps the win.121
                            //env gate because stderr bypasses the ConsoleDashboard TUI entirely -
                            //the text lands wherever the cursor happens to be and smears over the
                            //status bar. (The cli now links Log.cpp as of upstream ee66c97, so
                            //this could move to Log later; the TUI reason for gating still holds.)
                            //Keeps the hex, which upstream's version drops - it is the whole
                            //point of the line when classifying an unrecognised script.
                            cerr << "nonstandard: " << txid << " hex=" << hex << "\n";
                        }
                    } else if (type=="witness_unknown") {
                        //a witness version this node does not understand.  Unspendable to us and
                        //carries no address, so there is nothing to record.
                    } else {
                        // A script type we have no handler for at all. Also silenced by
                        // default for the same TUI reason - printJson here dumped an entire
                        // JSON object over the dashboard.
                        if (envFlagSet("DGBCORE_DEBUG_SCRIPTS")) {
                            utils::printJson(val);
                            cerr << "Unexpected scriptPubKey.hex format: " << hex << "\n";
                        }
                    }
                }
            }
            ret.vout.push_back(output);
        }
        ret.blockhash = result["blockhash"].asString();
        ret.confirmations = result["confirmations"].asUInt();
        ret.time = result["time"].asUInt();
        ret.blocktime = result["blocktime"].asUInt();
    }

    return ret;
}

// decodescript: interprets a hex script, returning its disassembly, type,
// P2SH-wrapped address, required signatures, and addresses.
decodescript_t DigiByteCore::decodescript(const std::string& hexString) {
    string command = "decodescript";
    Value params, result;
    decodescript_t ret;

    params.append(hexString);
    result = sendcommand(command, params);

    ret.assm = result["asm"].asString();
    ret.reqSigs = result["reqSigs"].asInt();
    ret.type = result["type"].asString();
    ret.p2sh = result["p2sh"].asString();

    for (ValueIterator it = result["addresses"].begin(); it != result["addresses"].end(); it++) {
        Value val = (*it);
        ret.addresses.push_back(val.asString());
    }

    return ret;
}

// decoderawtransaction: decodes a raw tx hex string into its structured form
// (vin/vout, scripts, sequence). Output values are stored as DGB and sats.
decoderawtransaction_t DigiByteCore::decoderawtransaction(const string& hexString) {
    string command = "decoderawtransaction";
    Value params, result;
    decoderawtransaction_t ret;

    params.append(hexString);
    result = sendcommand(command, params);

    ret.txid = result["txid"].asString();
    ret.hash = result["hash"].asString();
    ret.size = result["size"].asUInt();
    ret.vsize = result["vsize"].asUInt();
    ret.weight = result["weight"].asUInt();
    ret.version = result["version"].asInt();
    ret.locktime = result["locktime"].asInt();
    for (ValueIterator it = result["vin"].begin(); it != result["vin"].end();
         it++) {
        Value val = (*it);
        vin_t input;
        input.txid = val["txid"].asString();
        input.n = val["vout"].asUInt();
        input.scriptSig.assm = val["scriptSig"]["asm"].asString();
        input.scriptSig.hex = val["scriptSig"]["hex"].asString();
        for (ValueIterator it3 = val["txinwitness"].begin(); it3 != val["txinwitness"].end(); it3++) {
            input.txinwitness.push_back((*it3).asString());
        }
        input.sequence = val["sequence"].asUInt();
        ret.vin.push_back(input);
    }

    for (ValueIterator it = result["vout"].begin(); it != result["vout"].end();
         it++) {
        Value val = (*it);
        vout_t output;

        output.value = val["value"].asDouble();
        output.valueS = (uint64_t) round(val["value"].asDouble() * 100000000); //todo temp fix
        //output.valueS= _dgbToSat(val["value"].asString());
        output.n = val["n"].asUInt();
        output.scriptPubKey.assm = val["scriptPubKey"]["asm"].asString();
        output.scriptPubKey.hex = val["scriptPubKey"]["hex"].asString();
        output.scriptPubKey.reqSigs = val["scriptPubKey"]["reqSigs"].asInt();

        output.scriptPubKey.type = val["scriptPubKey"]["type"].asString();
        //P02-D01: v9.26.7 emits only the singular "address"; this loop used to read the plural only
        normalizeScriptPubKeyAddresses(val["scriptPubKey"], output.scriptPubKey.addresses);

        ret.vout.push_back(output);
    }

    return ret;
}

string DigiByteCore::sendrawtransaction(const string& hexString, bool highFee) {
    string command = "sendrawtransaction";
    Value params, result;
    params.append(hexString);
    params.append(highFee);
    result = sendcommand(command, params);

    return result.asString();
}

string DigiByteCore::createrawtransaction(const vector<txout_t>& inputs, const map<string, double>& amounts) {
    string command = "createrawtransaction";
    Value params, result;

    Value vec(Json::arrayValue);
    for (vector<txout_t>::const_iterator it = inputs.begin(); it != inputs.end(); it++) {
        Value val;
        txout_t tmp = (*it);

        val["txid"] = tmp.txid;
        val["vout"] = tmp.n;

        vec.append(val);
    }

    Value obj(Json::objectValue);
    for (map<string, double>::const_iterator it = amounts.begin(); it != amounts.end(); it++) {
        obj[(*it).first] = RoundDouble((*it).second);
    }

    params.append(vec);
    params.append(obj);
    result = sendcommand(command, params);

    return result.asString();
}

string DigiByteCore::createrawtransaction(const vector<txout_t>& inputs, const map<string, string>& amounts) {
    string command = "createrawtransaction";
    Value params, result;

    Value vec(Json::arrayValue);
    for (vector<txout_t>::const_iterator it = inputs.begin(); it != inputs.end(); it++) {
        Value val;
        txout_t tmp = (*it);

        val["txid"] = tmp.txid;
        val["vout"] = tmp.n;

        vec.append(val);
    }

    Value obj(Json::objectValue);
    for (map<string, string>::const_iterator it = amounts.begin(); it != amounts.end(); it++) {
        obj[(*it).first] = (*it).second;
    }

    params.append(vec);
    params.append(obj);
    result = sendcommand(command, params);

    return result.asString();
}

// signrawtransaction using only the wallet's keys. Optional `inputs` supply
// prevout script/redeemScript hints; redeemScript is only sent if non-empty.
signrawtransaction_t DigiByteCore::signrawtransaction(const string& rawTx, const vector<signrawtxin_t> inputs) {
    string command = "signrawtransaction";
    Value params, result;
    signrawtransaction_t ret;

    params.append(rawTx);
    Value vec(Json::arrayValue);
    for (vector<signrawtxin_t>::const_iterator it = inputs.begin(); it != inputs.end(); it++) {
        Value val;
        signrawtxin_t tmp = (*it);
        val["txid"] = tmp.txid;
        val["vout"] = tmp.n;
        val["scriptPubKey"] = tmp.scriptPubKey;
        if (tmp.redeemScript != "") {
            val["redeemScript"] = tmp.redeemScript;
        }
        vec.append(val);
    }

    params.append(vec);
    result = sendcommand(command, params);

    ret.hex = result["hex"].asString();
    ret.complete = result["complete"].asBool();

    return ret;
}

// signrawtransaction with explicit private keys and a chosen sighash type (see
// the overload above for the wallet-key-only form).
signrawtransaction_t DigiByteCore::signrawtransaction(const string& rawTx, const vector<signrawtxin_t> inputs,
                                                      const vector<string>& privkeys, const string& sighashtype) {
    string command = "signrawtransaction";
    Value params, result;
    signrawtransaction_t ret;

    params.append(rawTx);
    Value vec1(Json::arrayValue);
    for (vector<signrawtxin_t>::const_iterator it = inputs.begin(); it != inputs.end(); it++) {
        Value val;
        signrawtxin_t tmp = (*it);
        val["txid"] = tmp.txid;
        val["vout"] = tmp.n;
        val["scriptPubKey"] = tmp.scriptPubKey;
        if (tmp.redeemScript != "") {
            val["redeemScript"] = tmp.redeemScript;
        }
        vec1.append(val);
    }

    Value vec2(Json::arrayValue);
    for (vector<string>::const_iterator it = privkeys.begin(); it != privkeys.end(); it++) {
        Value val;
        vec2.append((*it));
    }

    params.append(vec1);
    params.append(vec2);
    params.append(sighashtype);
    result = sendcommand(command, params);

    ret.hex = result["hex"].asString();
    ret.complete = result["complete"].asBool();

    return ret;
}

vector<string> DigiByteCore::getrawmempool() {
    string command = "getrawmempool";
    Value params, result;
    vector<string> ret;

    // TBD
    // Two different return types here
    params.append(false);
    result = sendcommand(command, params);

    for (ValueIterator it = result.begin(); it != result.end(); it++) {
        ret.push_back((*it).asString());
    }

    return ret;
}

string DigiByteCore::getrawchangeaddress() {
    string command = "getrawchangeaddress";
    Value params, result;
    result = sendcommand(command, params);

    return result.asString();
}

// gettxout: details of the unspent output txid:n (optionally counting the
// mempool), unpacked into a utxoinfo_t.
utxoinfo_t DigiByteCore::gettxout(const std::string& txid, int n, bool includemempool) {
    string command = "gettxout";
    Value params, result;
    utxoinfo_t ret;

    params.append(txid);
    params.append(n);
    params.append(includemempool);
    result = sendcommand(command, params);

    ret.bestblock = result["bestblock"].asString();
    ret.confirmations = result["confirmations"].asInt();
    ret.value = result["value"].asDouble();

    ret.scriptPubKey.assm = result["scriptPubKey"]["asm"].asString();
    ret.scriptPubKey.hex = result["scriptPubKey"]["hex"].asString();
    ret.scriptPubKey.reqSigs = result["scriptPubKey"]["reqSigs"].asInt();
    ret.scriptPubKey.type = result["scriptPubKey"]["type"].asString();
    //P02-D01: v9.26.7 emits only the singular "address"; this loop used to read the plural only
    normalizeScriptPubKeyAddresses(result["scriptPubKey"], ret.scriptPubKey.addresses);

    ret.version = result["version"].asInt();
    ret.coinbase = result["coinbase"].asBool();

    return ret;
}

utxosetinfo_t DigiByteCore::gettxoutsetinfo() {
    string command = "gettxoutsetinfo";
    Value params, result;
    utxosetinfo_t ret;
    result = sendcommand(command, params);

    ret.height = result["height"].asInt();
    ret.bestblock = result["bestblock"].asString();
    ret.transactions = result["transactions"].asInt();
    ret.txouts = result["txouts"].asInt();
    ret.bytes_serialized = result["bytes_serialized"].asInt();
    ret.hash_serialized = result["hash_serialized"].asString();
    ret.total_amount = result["total_amount"].asDouble();

    return ret;
}

/**
 * This function would convert a correctly formed string decimal value to sats
 * However the original api is returning a double converted to string which results in rounding error and this does not work
 * @param value - string number
 * @return
 */
uint64_t DigiByteCore::_dgbToSat(std::string value) {
    //handle possible scientific notation
    size_t ePosition = value.find("e");
    int decimalOffset = 0;
    if (ePosition != std::string::npos) {
        //value is in scientific notation
        decimalOffset = stoi(value.substr(ePosition + 1));
        value.erase(ePosition); //erase any characters beyond e(inclusive)
    }

    //convert to satoshi string value
    size_t decimalPosition = value.find("."); //find where decimal is
    if (decimalPosition == std::string::npos) {
        value.append(".0"); //if no decimal add one
        decimalPosition = value.length() - 2;
    }
    value.append("0000000");                          //make sure there are at least 8 decimals
    value.erase(decimalPosition, 1);                  //erase the decimal
    value.erase(decimalPosition + 8 + decimalOffset); //erase any characters beyond 1 decimal


    //convert to 64-bit number
    uint64_t result;
    std::istringstream iss(value);
    iss >> result;
    return result;
}

/**
 * Which wallet generation DigiByte Core is.
 *
 * getnetworkinfo names the version outright, so ask that first.  The fallback below infers it from
 * the shape of a getrawtransaction reply, which cannot separate v9 from v8 - both return
 * scriptPubKey.address where v7 returned scriptPubKey.addresses - and that inference runs as a side
 * effect of any getrawtransaction call, so it can be cached before this is ever called.  The node's
 * own answer therefore has to override it rather than the other way round.
 */
DigiByteCore::WalletVersion DigiByteCore::coreVersion() {
    if (_walletVersionFromNode) return _walletVersion;

    int nodeVersion = getNodeVersion(); //eg 92605 for 9.26.5
    if (nodeVersion > 0) {
        if (nodeVersion >= 90000) {
            _walletVersion = v9;
        } else if (nodeVersion >= 80000) {
            _walletVersion = v8;
        } else {
            _walletVersion = v7;
        }
        _walletVersionFromNode = true;
        return _walletVersion;
    }

    //node did not answer - fall back to whatever the reply shape said
    if (_walletVersion != unknown) return _walletVersion;
    getrawtransaction("0378a92db8025318a129c83e2ee0766a5908550ef7b4619e8a325c9c69873a4b",true); //force wallet version to be set
    return _walletVersion;
}

std::string DigiByteCore::walletVersionName(WalletVersion version) {
    switch (version) {
        case v7: return "7.17.3 or older";
        case v8: return "8.22.0";
        case v9: return "9 or newer";
        default: return "of unknown version";
    }
}

int DigiByteCore::getNodeVersion() {
    try {
        Value params(Json::arrayValue);
        Value result = sendcommand("getnetworkinfo", params);
        if (!result.isMember("version")) return 0;
        return result["version"].asInt();
    } catch (const exception& e) {
        return 0; //treat an unanswerable node as unknown rather than as too old
    }
}