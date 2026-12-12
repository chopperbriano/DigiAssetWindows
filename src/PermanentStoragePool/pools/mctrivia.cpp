//
// Created by mctrivia on 04/11/23.
//
//
// mctrivia.cpp - implementation of the networked Permanent Storage Pool client
// (see mctrivia.h), named for mctrivia who designed this elegant pool protocol.
// Contains the two background thread bodies (keepalive + permanent fetcher), the
// HTTP glue to the pool server, cost/enable logic for asset creators, and the
// bad-list maintenance. Registration + payouts are handled by whichever pool you
// point psp<index>server at (the community DigiStamp pool by default, or your
// own); the legacy /list endpoint is probed only for diagnostics.
//

#include "mctrivia.h"
#include "AppMain.h"
#include "Config.h"
#include "CurlHandler.h"
#include "IPFS.h"
#include "Log.h"
#include "DigiAssetConstants.h"
#include "crypto/SHA256.h"
#include <jsoncpp/json/json.h>
#include <algorithm>
#include <random>
#include <atomic>
#include <chrono>
#include <cmath>
#include <set>
#include <sstream>
#include <thread>
using namespace std;

namespace {
    // Default base URL for the pool server used when `psp<index>server` is not set
    // in config.cfg. mctrivia's DigiAssetX pool (https://ipfs.digiassetx.com)
    // pioneered permanent storage and the payout protocol this builds on - huge
    // credit to that original work. The Windows fork simply defaults to the
    // community DigiStamp pool, and you can point at ANY pool - including your
    // own - by setting that pool's server key (e.g. `psp2server=http://127.0.0.1:14028`
    // for a local DigiAssetPoolServer.exe). Keep this in sync with the wizard
    // default in src/main.cpp.
    const std::string DEFAULT_POOL_BASE = "https://pool.digistamp.co";

    ///The bad list refresh happens on the chain analyzer's thread(isAssetBad is called while
    ///processing an issuance), so an unresponsive pool server used to stop the whole node on
    ///whichever block the next issuance was in.  Bounded here: a stale bad list is harmless
    const unsigned int PSP_SERVER_TIMEOUT_MS = 30000;

    /**
     * Describe a pool reply the client couldn't use, in terms an operator can act
     * on. CurlHandler hands back the body for ANY status, so without this a 502
     * from Caddy (pool app down behind a live front end - the 2026-09-26 outage)
     * logged as "returned non-JSON (len=0)", which reads like a parsing bug.
     */
    std::string describePoolReply(long status, const std::string& body) {
        std::string what = status ? "HTTP " + std::to_string(status) : std::string("no HTTP status");
        if (status == 502 || status == 503 || status == 504) {
            what += " - the pool's web front end answered but the pool server behind it did not (DigiAssetPoolServer down or restarting); nothing new can be pinned until it is back";
        } else if (status == 401 || status == 403) {
            what += " - the pool refused the request";
        } else if (status == 404) {
            what += " - not found on the pool";
        } else if (status >= 500) {
            what += " - pool server error";
        } else if (status >= 200 && status < 300 && body.empty()) {
            what += " with nothing in it - on the pool box itself this is the router not looping back to its own public IP (use psp server http://127.0.0.1:14028 there); elsewhere check for a proxy or filter in the way";
        }
        if (body.empty()) return what + ", empty body";
        std::string snip = body.substr(0, 160);
        for (char& c: snip) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        return what + ", body: \"" + snip + (body.size() > 160 ? "...\"" : "\"");
    }

    /**
     * What a request error means for an operator. Every node talks to the same pool, so
     * when this one alone can't reach it the trouble is between this PC and the internet,
     * not at the pool - say so, or people chase the pool.
     */
    std::string connectionHint(const std::string& error) {
        if (error.find("resolve") != std::string::npos) {
            return " - this PC could not look up the pool's address (DNS), so its internet connection or router is not answering";
        }
        if (error.find("Failed to send") != std::string::npos || error.find("Failed to receive") != std::string::npos ||
            error.find("timed out") != std::string::npos || error.find("connect") != std::string::npos) {
            return " - the connection from this PC to the internet dropped (if it keeps happening, the router is usually "
                   "overloaded: see \"Pool unreachable\" in NODE-SETUP.md)";
        }
        return "";
    }

    /**
     * A home connection that blinks (a busy router, Wi-Fi, DNS) fails a request and the same
     * request a few seconds later works, so try twice more - 10s, then 30s later - before
     * calling it a failure. Only transport errors are retried: an HTTP error status comes
     * back as a reply. Every request retried here is safe to repeat. `running` cuts the wait
     * short at shutdown.
     */
    template<typename Call>
    auto withRetry(Call call, const std::atomic<bool>& running) -> decltype(call()) {
        const int waitSeconds[] = {10, 30};
        for (int attempt = 0;; ++attempt) {
            try {
                return call();
            } catch (const std::exception&) {
                if (attempt >= 2 || !running.load()) throw;
            }
            for (int i = 0; i < waitSeconds[attempt] * 5 && running.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    }

    ///after a failed keepalive or permanent-page fetch, try again this soon rather than at the
    ///normal 20 / 10 minute interval - the pool counts a node online by its keepalives
    const int RETRY_AFTER_FAILURE_SECONDS = 120;

    std::string minutesSince(std::chrono::steady_clock::time_point t) {
        auto mins = std::chrono::duration_cast<std::chrono::minutes>(std::chrono::steady_clock::now() - t).count();
        return std::to_string(mins) + " min";
    }

    ///max wait for the metadata of the issuance being costed.  Same reasoning: getCost runs on an
    ///rpc thread and used to wait for a cid the node may never be able to fetch.  Generous rather
    ///than snappy - the file is normally one this node just published, but if it has to come from
    ///the network it is up to 2MB over whatever link the operator has
    const unsigned int PSP_METADATA_WAIT_MS = 300000;

    ///largest reply accepted from a pool server.  Its biggest answers are the permanent list
    ///pages and bad.json, a few MB at most; anything near this is a broken or hostile server,
    ///and every byte of it would be held in memory
    const size_t PSP_SERVER_MAX_BYTES = 64 * 1024 * 1024;

    ///A pool's reply as it may appear in the log: at most 300 characters, control characters
    ///(newlines, terminal escape codes) replaced.  The whole reply - up to 64 MB - went in as-is,
    ///and the console dashboard prints the log.
    std::string forLog(const std::string& reply) {
        std::string out = reply.substr(0, 300);
        for (char& c: out) {
            if ((static_cast<unsigned char>(c) < 0x20) || (c == 0x7f)) c = ' ';
        }
        if (reply.size() > 300) out += "... (" + std::to_string(reply.size()) + " bytes)";
        return out;
    }

    // Serializes read-modify-write updates to config.cfg. Config::write() rewrites
    // the whole file, so two pool instances (or the startup path + a fetcher
    // thread) persisting concurrently could clobber each other's change. Shared by
    // ALL pool instances/subclasses since a single config.cfg is the resource.
    std::mutex& configWriteMutex() {
        static std::mutex m;   // function-local static: constructed on first use, never destroyed
        return m;
    }
}

mctrivia::mctrivia() : _keepRunning(false), _fetcherRunning(false) {}
mctrivia::~mctrivia() { stop(); }



string mctrivia::getName() {
    return "MCTrivia's PSP";
}
string mctrivia::getDescription() {
    return "Originally operated by digiassetX Inc and continued to run by Matthew Cornelisse.  This pool makes sure asset metadata is always available and pays others DigiAsset Core nodes to help distribute the metadata.";
}
string mctrivia::getURL() {
    return _baseUrl.empty() ? defaultServer() : _baseUrl;
}

// psp<index> config prefix, derived from the base-assigned pool index so each
// pool reads its own keys without a hardcoded prefix.
string mctrivia::configPrefix() const {
    return "psp" + std::to_string(_poolIndex);
}

// Base pool server URL when psp<index>server is unset. mctrivia + digistamp use
// the DigiStamp pool; custompool overrides to "" (inert until configured).
string mctrivia::defaultServer() const {
    return DEFAULT_POOL_BASE;
}

// Apply the configurable pricing knobs to the raw size-based cost. Defaults
// (100% / no floor) preserve the historical cheap pricing.
uint64_t mctrivia::applyPricing(uint64_t baseCost, double exchangeRate) const {
    // Scale the size-based cost by the operator's percentage (100 = unchanged).
    // Note we do NOT short-circuit on baseCost==0: an operator who set a minimum
    // floor still expects it applied to a zero-size issuance (L2).
    uint64_t cost = static_cast<uint64_t>(baseCost * (_costPercent / 100.0));
    if (_minCostUsdCents > 0) {
        if (exchangeRate > 0.0) {
            // exchangeRate is DGB sats per USD; convert the cents floor to sats.
            uint64_t minSat = static_cast<uint64_t>(ceil(_minCostUsdCents / 100.0 * exchangeRate));
            if (cost < minSat) cost = minSat;
        }
        // If the exchange rate is unavailable (<=0) we can't convert the cents
        // floor to sats, so leave `cost` unchanged rather than dividing by / scaling
        // against a bogus rate (L3). enable() still floors the output to DIGIBYTE_DUST.
    }
    return cost;
}

/**
 * Returns the cost of including in psp.
 * May throw DigiAsset::exceptionInvalidMetaData, or PermanentStoragePool::exceptionCantEnablePSP()
 * @param tx
 * @return in DGB sats
 */
uint64_t mctrivia::getCost(const DigiByteTransaction& tx) {
    //check if even an issuance tx
    if (!tx.isIssuance()) return 0;

    uint64_t size = 0;

    //find the metadata and get its size
    DigiAsset asset = tx.getIssuedAsset();
    string cid = asset.getCID();
    IPFS* ipfs = AppMain::GetInstance()->getIPFS();
    try {
        size += ipfs->getSize(cid);
    } catch (...) {
        return 0; // Can't determine size — assume free or skip
    }

    //download the metadata and decode it.  Bounded: an issuance whose metadata the node can not
    //produce should fail the rpc call with an error, not leave the caller waiting forever
    string metadataStr = ipfs->callOnDownloadSync(cid, "", PSP_METADATA_WAIT_MS);
    Json::CharReaderBuilder rbuilder;
    Json::Value metadata;
    istringstream s(metadataStr);
    string errs;
    if (!Json::parseFromStream(rbuilder, s, &metadata, &errs)) throw DigiAsset::exceptionInvalidMetaData(); //Improperly formatted

    //Check if there is a data.urls section
    if (!metadata.isMember("data") || !metadata["data"].isObject()) throw DigiAsset::exceptionInvalidMetaData(); //Improperly formatted
    Json::Value data = metadata["data"];
    if (!data.isMember("urls") || !data["urls"].isArray()) throw DigiAsset::exceptionInvalidMetaData(); //Improperly formatted
    Json::Value urls = data["urls"];

    //Go through URLs and get the size of the ones we care about
    for (const auto& obj: urls) {
        //Ignore all links that don't have name and url
        if (!obj.isMember("name") || !obj["name"].isString()) continue;
        if (!obj.isMember("url") || !obj["url"].isString()) continue;
        string name = obj["name"].asString();
        string url = obj["url"].asString();

        //Ignore links not on IPFS
        if (!ipfs->isIPFSurl(url)) throw PermanentStoragePool::exceptionCantEnablePSP(); //Not on IPFS so can't be included in the PSP

        //add to size value
        try {
            size += ipfs->getSize(url.substr(7));
        } catch (...) {
            // Can't size — skip
        }
    }

    //convert size to DGB sats: $1.20 USD per MB, exchange rate is DGB sats per US dollar.
    //Must stay the exact inverse of serializeMetaProcessor's
    //   bytes = 1000000 * dgb / (exchangeRate * 1.2)
    //or pay ins won't buy the number of bytes the pool expects
    Database* db = AppMain::GetInstance()->getDatabase();
    double exchangeRate = db->getCurrentExchangeRate(DigiAssetConstants::standardExchangeRates[1]); //USD
    uint64_t baseCost = static_cast<uint64_t>(ceil(size * 1.2 * exchangeRate / 1000000.0));
    return applyPricing(baseCost, exchangeRate);
}

/**
 * Throws
 *      DigiAsset::exceptionInvalidMetaData - Asset meta data is improperly formed
 *      PermanentStoragePool::exceptionCantEnablePSP - transaction is not an issuance
 *      DigiByteTransaction::exceptionNotEnoughFunds - not enough funds left in the inputs to pay for added output
 * @param tx
 */
void mctrivia::enable(DigiByteTransaction& tx) {
    //make sure transaction is even an issuance
    if (!tx.isIssuance()) throw exceptionCantEnablePSP();

    //get cost
    uint64_t cost = getCost(tx);

    //an output below the dust threshold would make the whole tx unrelayable.  Overpaying
    //slightly is harmless(pay in simply buys more storage than needed)
    if (cost < DigiAssetConstants::DIGIBYTE_DUST) cost = DigiAssetConstants::DIGIBYTE_DUST;

    //check if there is already an output to output address:
    const string outputAddress = "dgb1qjnzadu643tsfzjqjydnh06s9lgzp3m4sg3j68x";
    for (size_t i = 0; i < tx.getOutputCount(); i++) {
        if (tx.getOutput(i).address == outputAddress) throw exceptionCantEnablePSP(); //extremely unlikely so don't bother handling the edge case
    }

    //create an output transaction and try to add it to the tx
    tx.addDigiByteOutput(outputAddress, cost);
}
/**
 * Loads this pool's configuration from config.cfg. All keys use this pool's
 * own psp<index> prefix (configPrefix()), so e.g. the DigiStamp pool at index 2
 * reads psp2visible/psp2server/psp2secret/psp2permanentpage. Reads visibility,
 * the pool server base URL (trailing slashes stripped), a persistent node
 * identity (generated and written back on first run), and the permanent-list
 * walker page. Side effect: may write a freshly generated psp<index>secret back
 * to config.cfg.
 */
void mctrivia::_setConfig(const Config& config) {
    _visible = config.getBool(configPrefix() + "visible", true);

    // Pool server base URL. Defaults to defaultServer() (the DigiStamp pool for
    // mctrivia/digistamp). Set psp<index>server=http://... in config.cfg to point
    // at a different pool - e.g. a local DigiAssetPoolServer.exe you run yourself
    // for full control over registration + payouts.
    _baseUrl = config.getString(configPrefix() + "server", defaultServer());
    // Strip any trailing slash so later url construction like `_baseUrl +
    // "/permanent/..."` produces clean paths regardless of how the user
    // wrote the config value.
    while (!_baseUrl.empty() && _baseUrl.back() == '/') _baseUrl.pop_back();

    // Persistent node identity. Historically this was a fresh random string on
    // every startup — harmless-looking but meant the server saw us as a new
    // identity each restart. Read from config; generate + persist on first run.
    _secretCode = config.getString(configPrefix() + "secret", "");
    if (_secretCode.empty()) {
        //An existing secret is kept, since the pool binds it to this node; an old short
        //one is replaced through the pool's identity proof (proveIdentity)
        _secretCode = strongSecret();
        try {
            std::lock_guard<std::mutex> cfgLock(configWriteMutex());
            Config writable("config.cfg");
            writable.setString(configPrefix() + "secret", _secretCode);
            writable.write();
        } catch (...) {
            Log::GetInstance()->addMessage(
                    "Could not persist " + configPrefix() + "secret to config.cfg; will regenerate next run",
                    Log::WARNING);
        }
    }

    // Permanent-list walker page. Defaults to 23 (the currently active page as
    // of 2026-04-11). Advancing happens in permanentFetcherTask.
    _permanentPage = static_cast<unsigned int>(config.getInteger(configPrefix() + "permanentpage", 23));

    // Configurable pricing. Defaults preserve the historical cheap pricing
    // (100% of the size-based cost, no minimum). Raise psp<index>costpercent
    // (e.g. 10000 = 100x) or set psp<index>mincostcents (e.g. 100 = $1 floor).
    _costPercent = config.getInteger(configPrefix() + "costpercent", 100);
    if (_costPercent < 0) _costPercent = 0;   // guard: a negative % would make baseCost*(pct/100.0) negative, and casting a negative double to uint64_t is UB (wraps huge)
    int mincents = config.getInteger(configPrefix() + "mincostcents", 0);
    _minCostUsdCents = (mincents > 0) ? static_cast<unsigned int>(mincents) : 0;
}

/**
 * Starts the background threads. One keepalive thread (pings the server every
 * 20 min), one fetcher thread (walks /permanent/<page>.json and probes /list).
 */
void mctrivia::start() {
    if (!_keepRunning.load()) {
        _keepRunning.store(true);
        _keepAliveThread = std::thread(&mctrivia::keepAliveTask, this);
    }
    if (!_fetcherRunning.load()) {
        _fetcherRunning.store(true);
        _permanentFetcherThread = std::thread(&mctrivia::permanentFetcherTask, this);
    }
}

/**
 * Stops the background threads.
 */
void mctrivia::stop() {
    _keepRunning.store(false);
    _fetcherRunning.store(false);
    if (_keepAliveThread.joinable()) {
        _keepAliveThread.join();
    }
    if (_permanentFetcherThread.joinable()) {
        _permanentFetcherThread.join();
    }
}

/**
 * Lets the server know we are sharing data. The /keepalive endpoint always
 * echoes "unsubscribe failed will time out anyways" regardless of state — it's
 * an activity ping and nothing more. We still call it to remain visible on the
 * public node map.
 */
void mctrivia::keepAliveTask() {
    Log* log = Log::GetInstance();
    log->addMessage("PSP keepalive thread started (will ping every 20 minutes)", Log::INFO);
    while (_keepRunning.load()) {
        //make keep alive request.  _callServer logs a failed keepalive itself (noteKeepaliveResult)
        //and does not throw for one
        try {
            _callServer(KEEP_ALIVE);
        } catch (const std::exception& e) {
            log->addMessage("PSP keepalive task exception: " + std::string(e.what()), Log::WARNING);
        } catch (...) {
            log->addMessage("PSP keepalive task: unknown exception", Log::WARNING);
        }

        //sleep for 20 minutes (2 after a failure), but wake up every 200ms so stop()/shutdown
        //returns promptly (10s chunks made stop() block up to 10s - still slow to shut down)
        const int ticks = (_keepaliveFailStreak == 0) ? 6000 : RETRY_AFTER_FAILURE_SECONDS * 5;
        for (int i = 0; i < ticks && _keepRunning.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

/**
 * Walks the /permanent/<page>.json list and pins every CID to IPFS. When a
 * page reports `done: true`, advances to the next page and persists progress
 * to config.cfg so restarts don't re-walk from scratch.
 *
 * This is the core "what should this node pin" signal in mctrivia's protocol,
 * and the pinning is genuinely useful work regardless of which pool handles
 * registration + payouts (that's whatever pool you point psp<index>server at).
 */
void mctrivia::permanentFetcherTask() {
    Log* log = Log::GetInstance();
    log->addMessage("PSP permanent fetcher thread started (page=" +
                    std::to_string(_permanentPage) + ")",
                    Log::INFO);

    int probeCounter = 0;

    while (_fetcherRunning.load()) {
        // Fetch current page. If `done` comes back true, advance and persist.
        try {
            bool done = fetchAndPinPermanentPage(_permanentPage);
            if (done) {
                _permanentPage++;
                try {
                    std::lock_guard<std::mutex> cfgLock(configWriteMutex());
                    Config writable("config.cfg");
                    writable.setInteger(configPrefix() + "permanentpage", static_cast<int>(_permanentPage));
                    writable.write();
                } catch (...) {
                    // Non-fatal — worst case we re-walk the page next restart.
                }
                log->addMessage("PSP permanent page " +
                                std::to_string(_permanentPage - 1) +
                                " complete, advancing to " +
                                std::to_string(_permanentPage),
                                Log::INFO);
            }
        } catch (const std::exception& e) {
            log->addMessage(std::string("PSP permanent fetch exception: ") + e.what(),
                            Log::WARNING);
            std::lock_guard<std::mutex> lk(_healthMutex);
            _permanentFetchHealth = Health::Broken;
        }

        // Probe the /list endpoint once per 3 iterations (~30 min). Purely
        // diagnostic: registration + payouts are handled by whichever pool you
        // point psp<index>server at, so this legacy endpoint's response just drives a
        // dashboard indicator - if it responds, the dashboard reflects it with no
        // client update. Wrapped in its own try/catch so a transport error can
        // never take down the fetcher thread.
        if ((probeCounter % 3) == 0) {
            try {
                probeListEndpoint();
            } catch (const std::exception& e) {
                log->addMessage(std::string("PSP /list probe exception: ") + e.what(),
                                Log::DEBUG);
            } catch (...) {
                log->addMessage("PSP /list probe unknown exception", Log::DEBUG);
            }
        }
        probeCounter++;

        // Sleep ~10 minutes between iterations (2 after a failed fetch), checking the stop
        // flag every 200ms so stop()/shutdown returns promptly (was 10s chunks -> up to 10s to stop).
        const int ticks = (_permanentFailStreak == 0) ? 3000 : RETRY_AFTER_FAILURE_SECONDS * 5;
        for (int i = 0; i < ticks && _fetcherRunning.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

/**
 * Log a failed /permanent fetch and mark the fetcher Broken. The first failure of
 * a run says the pool is unusable; later ones carry the streak length and how long
 * it has lasted, so a log excerpt alone shows an outage's start and duration.
 */
void mctrivia::notePermanentFailure(const std::string& what) {
    if (_permanentFailStreak++ == 0) _permanentFailSince = std::chrono::steady_clock::now();
    std::string streak = (_permanentFailStreak == 1)
            ? std::string(" - nothing new will be pinned until this clears")
            : " (failure " + std::to_string(_permanentFailStreak) + " in a row, for " +
                      minutesSince(_permanentFailSince) + ")";
    Log::GetInstance()->addMessage("PSP permanent " + what + streak, Log::WARNING);
    std::lock_guard<std::mutex> lk(_healthMutex);
    _permanentFetchHealth = Health::Broken;
}

/**
 * 32 characters, each drawn straight from the OS random source: 165 bits. The
 * old 8-character secret came from an mt19937 seeded once, so at most 2^32
 * secrets were possible.
 */
std::string mctrivia::strongSecret() {
    static const char chars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    std::random_device rd;
    std::string out;
    for (int i = 0; i < STRONG_SECRET_LENGTH; i++) out += chars[rd() % 36];
    return out;
}

/**
 * Prove to the pool that this node holds the IPFS key of the id it registers
 * under, when the keepalive reply asks ("identity":{"nonce":...}). The nonce is
 * signed with the node's libp2p key (kubo key/sign) and the pool checks it with
 * its own kubo. Without it, anyone could register this node's IPFS id first and
 * be paid for its storage; with it, the real node always wins its id back.
 *
 * The same exchange retires a short legacy secret: the proof binds a NEW strong
 * secret (kept in <prefix>secretnext until the pool confirms, so every retry
 * offers the same one), and only after the pool accepts it does config.cfg's
 * secret change. Never throws.
 */
void mctrivia::proveIdentity(const std::string& response, const std::string& peerId, const std::string& address) {
    Log* log = Log::GetInstance();
    try {
        Json::Value root;
        Json::CharReaderBuilder builder;
        std::istringstream in(response);
        std::string errs;
        if (!Json::parseFromStream(builder, in, &root, &errs)) return;
        const Json::Value& idObj = root["identity"];
        if (!idObj.isObject()) return;   // proven already, or a pool that doesn't ask
        std::string nonce = idObj.get("nonce", "").asString();
        if (nonce.size() != 32) return;

        std::string secret = _secretCode;
        std::string oldSecret;
        if (_secretCode.size() < (size_t) STRONG_SECRET_LENGTH) {
            Config cfg("config.cfg");
            secret = cfg.getString(configPrefix() + "secretnext", "");
            if (secret.size() < (size_t) STRONG_SECRET_LENGTH) {
                secret = strongSecret();
                std::lock_guard<std::mutex> cfgLock(configWriteMutex());
                Config writable("config.cfg");
                writable.setString(configPrefix() + "secretnext", secret);
                writable.write();
            }
            oldSecret = _secretCode;
        }

        //must match PeerIdent::identityMessage in pool/PeerIdent.h
        SHA256 h;
        h.update(secret);
        std::string message = "digiasset-pool-identity:" + nonce + ":" + SHA256::toString(h.digest());
        std::string signature = AppMain::GetInstance()->getIPFS()->signWithPeerKey(message);

        std::string reply = CurlHandler::post(_baseUrl + "/identity",
                                              {{"peerId", peerId}, {"address", address}, {"secret", secret},
                                               {"oldsecret", oldSecret}, {"nonce", nonce}, {"signature", signature}},
                                              PSP_SERVER_TIMEOUT_MS, PSP_SERVER_MAX_BYTES);
        if (reply.find("\"proven\":true") == std::string::npos) {
            long status = CurlHandler::lastHttpStatus();
            log->addMessage("Pool identity check not accepted (HTTP " + std::to_string(status) + ": " +
                                    (reply.empty() ? std::string("empty reply") : forLog(reply)) + ") - tried again at the next check-in",
                            _identityWarned ? Log::DEBUG : Log::WARNING);
            _identityWarned = true;
            return;
        }
        if (!oldSecret.empty()) {
            _secretCode = secret;
            std::lock_guard<std::mutex> cfgLock(configWriteMutex());
            Config writable("config.cfg");
            writable.setString(configPrefix() + "secret", secret);
            writable.setString(configPrefix() + "secretnext", "");
            writable.write();
        }
        log->addMessage(std::string("The pool confirmed this node's IPFS identity") +
                                (oldSecret.empty() ? "" : " and its new, stronger pool secret"),
                        Log::INFO);
    } catch (const std::exception& e) {
        log->addMessage(std::string("Pool identity check could not be answered: ") + e.what(),
                        _identityWarned ? Log::DEBUG : Log::WARNING);
        _identityWarned = true;
    } catch (...) {
    }
}

/**
 * Answer a pool's storage challenge. The pool pays nodes for the files they
 * hold and checks they hold them by asking for the hash of a random byte range
 * (pool/StoragePlan.h). Only pinned files are read, so answering never makes
 * this node download anything.
 */
void mctrivia::answerStorageChallenge(const std::string& response, const std::string& peerId) {
    Log* log = Log::GetInstance();
    try {
        Json::Value root;
        Json::CharReaderBuilder builder;
        std::istringstream in(response);
        std::string errs;
        if (!Json::parseFromStream(builder, in, &root, &errs)) return;
        const Json::Value& c = root["challenge"];
        if (!c.isObject()) return;   // a pool that does not challenge
        std::string id = c.get("id", "").asString();
        std::string cid = c.get("cid", "").asString();
        int64_t offset = c.get("offset", -1).asInt64();
        int64_t length = c.get("length", 0).asInt64();
        if (id.empty() || !IPFS::isValidCID(cid) || offset < 0 || length <= 0 || length > 1024 * 1024) return;

        IPFS* ipfs = AppMain::GetInstance()->getIPFS();
        if (!ipfs->isPinned(cid)) {
            log->addMessage("Pool storage check: " + cid + " is not pinned here, so it was not answered", Log::DEBUG);
            return;
        }
        std::string bytes = ipfs->catRange(cid, (uint64_t) offset, (uint64_t) length);
        SHA256 h;
        h.update(bytes);
        std::string answer = SHA256::toString(h.digest());

        std::string reply = withRetry([&]() {
            return CurlHandler::post(_baseUrl + "/proof",
                                     {{"peerId", peerId}, {"secret", _secretCode}, {"id", id}, {"sha256", answer}},
                                     PSP_SERVER_TIMEOUT_MS, PSP_SERVER_MAX_BYTES);
        }, _keepRunning);
        long status = CurlHandler::lastHttpStatus(); //of the try that returned (same thread)
        bool passed = reply.find("\"passed\":true") != std::string::npos;
        //a retry whose first try did arrive (only the reply was lost) is told "already answered"
        bool repeat = reply.find("already answered") != std::string::npos;
        //the pool could not read its own copy, so it judged nothing - not this node's failure
        bool unjudged = reply.find("\"passed\":null") != std::string::npos;
        std::string detail = reply.empty() ? std::string("empty reply") : forLog(reply);
        log->addMessage(std::string("Pool storage check on ") + cid + ": " +
                                (passed ? std::string("passed")
                                        : "not passed (HTTP " + std::to_string(status) + ": " + detail + ")"),
                        (passed || repeat || unjudged) ? Log::DEBUG : Log::WARNING);
    } catch (const std::exception& e) {
        log->addMessage(std::string("Pool storage check could not be answered: ") + e.what(), Log::DEBUG);
    } catch (...) {
    }
}

/**
 * Log a keepalive outcome. Failures get the streak/duration treatment above; the
 * first success after failures logs the recovery so the gap is bracketed.
 */
void mctrivia::noteKeepaliveResult(bool ok, const std::string& what) {
    Log* log = Log::GetInstance();
    if (ok) {
        if (_keepaliveFailStreak > 0) {
            log->addMessage("PSP keepalive accepted again after " + std::to_string(_keepaliveFailStreak) +
                            " failed attempt(s) over " + minutesSince(_keepaliveFailSince) +
                            " - the pool may not have counted this node online for that time.",
                            Log::INFO);
            _keepaliveFailStreak = 0;
        }
        return;
    }
    if (_keepaliveFailStreak++ == 0) _keepaliveFailSince = std::chrono::steady_clock::now();
    std::string streak = (_keepaliveFailStreak == 1)
            ? std::string()
            : " (failure " + std::to_string(_keepaliveFailStreak) + " in a row, for " +
                      minutesSince(_keepaliveFailSince) + ")";
    log->addMessage("PSP keepalive " + what + streak, Log::WARNING);
}

/**
 * Returns true if the page came back with `done: true`, meaning the caller
 * should advance to the next page. False otherwise (page still growing, or
 * fetch failed — either way, don't advance).
 */
bool mctrivia::fetchAndPinPermanentPage(unsigned int page) {
    Log* log = Log::GetInstance();
    const std::string url = _baseUrl + "/permanent/" + std::to_string(page) + ".json";

    std::string body;
    long status = 0;
    try {
        body = withRetry([&]() {
            std::string reply = CurlHandler::get(url, 30000, PSP_SERVER_MAX_BYTES);
            status = CurlHandler::lastHttpStatus();
            return reply;
        }, _fetcherRunning);
    } catch (const std::exception& e) {
        notePermanentFailure("could not reach " + url + ": " + e.what() + connectionHint(e.what()));
        return false;
    }

    // A 5xx is an outage even when the proxy wraps it in JSON, so judge the status
    // before the body. (A 404 carries the pool's {"error":...} envelope and is
    // handled below as "page not ready".)
    Json::Value root;
    Json::Reader reader;
    if (status >= 500 || !reader.parse(body, root)) {
        notePermanentFailure("page " + std::to_string(page) + " (" + url + ") unusable: " +
                             describePoolReply(status, body));
        return false;
    }
    if (_permanentFailStreak > 0) {
        log->addMessage("PSP pool reachable again: permanent page " + std::to_string(page) +
                        " fetched after " + std::to_string(_permanentFailStreak) +
                        " failed attempt(s) over " + minutesSince(_permanentFailSince) +
                        ". Assets minted during the gap may need a pool back-fill.",
                        Log::INFO);
        _permanentFailStreak = 0;
    }

    // Server error envelope: {"error":"..."}. Means the page doesn't exist yet
    // on the server (walker advanced past the frontier). Do NOT roll back —
    // the previous page is already `done:true` and rolling back would make us
    // re-pin its entire CID list on every iteration in a loop. Instead, stay
    // at this page and retry next iteration; the server will eventually start
    // populating it.
    if (root.isMember("error")) {
        log->addMessage("PSP permanent page " + std::to_string(page) +
                        " not ready on server: " + root["error"].asString(),
                        Log::DEBUG);
        std::lock_guard<std::mutex> lk(_healthMutex);
        _permanentFetchHealth = Health::Broken;
        return false;
    }

    // Extract daily payout counter if present (display-only; surfaces in dashboard).
    if (root.isMember("daily") && root["daily"].isString()) {
        std::lock_guard<std::mutex> lk(_healthMutex);
        _daily = root["daily"].asString();
    }

    // Walk the changes map. Each key is "<assetId>-<txhash>", value is a list
    // of CIDs that belong to that asset. Pin every CID via the local IPFS node.
    // Use the null-safe accessor in case we raced shutdown.
    IPFS* ipfs = AppMain::GetInstance()->getIPFSIfSet();
    if (!ipfs) {
        std::lock_guard<std::mutex> lk(_healthMutex);
        _permanentFetchHealth = Health::Broken;
        return false;
    }
    unsigned int pinAttempts = 0;
    unsigned int pinFailures = 0;

    if (root.isMember("changes") && root["changes"].isObject()) {
        const Json::Value& changes = root["changes"];
        for (auto it = changes.begin(); it != changes.end(); ++it) {
            const Json::Value& cidList = *it;
            if (!cidList.isArray()) continue;
            for (const auto& cidVal: cidList) {
                if (!cidVal.isString()) continue;
                const std::string cid = cidVal.asString();
                if (cid.empty()) continue;
                pinAttempts++;
                try {
                    ipfs->pin(cid);
                } catch (...) {
                    pinFailures++;
                    // Don't log each failure at INFO — there are 60-100 CIDs
                    // per page and IPFS can legitimately fail to find some.
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(_healthMutex);
        _permanentFetchHealth = Health::Ok;
    }

    log->addMessage("PSP permanent page " + std::to_string(page) +
                            " fetched (" + std::to_string(pinAttempts) + " CIDs, " +
                            std::to_string(pinFailures) + " pin failures)",
                    Log::DEBUG);

    bool done = root.isMember("done") && root["done"].isBool() && root["done"].asBool();
    return done;
}

/**
 * POSTs to /list/<floor>.json once. Best-effort - this legacy endpoint may or
 * may not respond depending on the pool in use; either way we record the result
 * for the dashboard indicator.
 */
void mctrivia::probeListEndpoint() {
    Log* log = Log::GetInstance();

    // Figure out a valid height floor. We use the chain analyzer's current
    // height if available, otherwise a sensible default.
    unsigned int height = 23301643;
    try {
        DigiByteCore* dgb = AppMain::GetInstance()->getDigiByteCoreIfSet();
        if (dgb) height = dgb->getBlockCount();
    } catch (...) {
        // Use the default — we just want to send a plausible value.
    }
    unsigned int floorHeight = (height / 100000) * 100000;

    IPFS* ipfs = AppMain::GetInstance()->getIPFSIfSet();
    std::string peerId;
    if (ipfs) {
        try {
            peerId = ipfs->getPeerId();
        } catch (...) {}
    }

    // Build minimal JSON body matching digiassetX/digiasset_node syncer.js shape.
    std::ostringstream body;
    body << "{\"height\":" << (height + 1)
         << ",\"version\":5"
         << ",\"show\":true";
    if (!peerId.empty()) {
        body << ",\"peerId\":\"" << peerId << "\"";
    }
    std::string payout = getPayoutAddress();
    if (!payout.empty()) {
        body << ",\"payout\":\"" << payout << "\"";
    }
    // Include our persistent identity secret so the pool can bind this peerId to
    // us on first registration and reject any later payout-address change that
    // doesn't present the matching secret (payout-address takeover guard, M1).
    if (!_secretCode.empty()) {
        body << ",\"secret\":\"" << _secretCode << "\"";
    }
    body << "}";

    const std::string url = _baseUrl + "/list/" + std::to_string(floorHeight) + ".json";
    std::string respBody;
    long status = 0;
    try {
        status = CurlHandler::postJson(url, body.str(), respBody, 15000, PSP_SERVER_MAX_BYTES); //a pool must not be able to fill memory
    } catch (const std::exception& e) {
        log->addMessage("PSP /list probe transport error: " + std::string(e.what()),
                        Log::DEBUG);
        std::lock_guard<std::mutex> lk(_healthMutex);
        _registrationHealth = Health::Broken;
        _lastRegistrationProbe = std::chrono::steady_clock::now();
        return;
    }

    log->addMessage("PSP /list probe: HTTP " + std::to_string(status) +
                            " body=" + forLog(respBody),
                    Log::DEBUG);

    // Parse payoutsEnabled out of the response body if present. Our own
    // pool server returns `{"payoutsEnabled":false,"phase":1,...}` as a
    // Phase 1 default and `{"payoutsEnabled":true,"phase":3,...}` once the
    // operator has flipped poolpayouts=1. Mctrivia's legacy server doesn't
    // include this field at all; absence means "unknown, assume false".
    bool parsedPayoutsEnabled = false;
    if (status >= 200 && status < 300) {
        Json::Value root;
        Json::Reader reader;
        if (reader.parse(respBody, root)) {
            if (root.isMember("payoutsEnabled") && root["payoutsEnabled"].isBool()) {
                parsedPayoutsEnabled = root["payoutsEnabled"].asBool();
            }
        }
    }

    std::lock_guard<std::mutex> lk(_healthMutex);
    if (status >= 200 && status < 300) {
        _registrationHealth = Health::Ok;
        _payoutsEnabled = parsedPayoutsEnabled;
        _payoutsEnabledKnown = true;
    } else {
        _registrationHealth = Health::Broken;
        _payoutsEnabled = false;
        _payoutsEnabledKnown = false;
    }
    _lastRegistrationProbe = std::chrono::steady_clock::now();
}

/**
 * Dead code: the 14 hard-coded pay-in addresses and the bytes-paid math were
 * an attempt to implement a fee-matching PSP protocol that was never actually
 * deployed server-side. No transaction on-chain has ever paid those addresses.
 * Returning "" means this pool never claims any issuance — which is correct:
 * real asset-to-pool matching happens via the /permanent/<page>.json list
 * fetched by the background thread, not via on-chain output scanning.
 */
string mctrivia::serializeMetaProcessor(const DigiByteTransaction& /*tx*/) {
    return "";
}

/**
 * Stub. Never reached because serializeMetaProcessor always returns "".
 */
unique_ptr<PermanentStoragePoolMetaProcessor> mctrivia::deserializeMetaProcessor(const string& serializedData) {
    return unique_ptr<PermanentStoragePoolMetaProcessor>(new mctriviaMetaProcessor(serializedData, _poolIndex));
}

/**
 * Function to make calls to PSP monitoring server
 * @param command
 * @return
 */
void mctrivia::_callServer(ServerCalls command, const string& extra) {
    Log* log = Log::GetInstance();
    string commandStr;
    string address = "NA";
    switch (command) {
        case UNSUBSCRIBE:
            commandStr = "unsubscribe";
            break;
        case KEEP_ALIVE:
            commandStr = "keepalive";
            address = getPayoutAddress();
            break;
        case REPORT:
            commandStr = "report";
            break;
    }

    //get values inside loop in case they have changed.  getPeerId() looks up this PC's public
    //IP, which fails the same way the pool request would when the connection is down
    IPFS* ipfs = AppMain::GetInstance()->getIPFS();
    string peerId;
    try {
        peerId = ipfs->getPeerId();
    } catch (const std::exception& e) {
        if (command != KEEP_ALIVE) throw;
        noteKeepaliveResult(false, "not sent: " + std::string(e.what()));
        return;
    }
    // Note: getPeerId() returns a full multiaddress like /ip4/X/tcp/Y/p2p/12D3Koo...
    // The server expects this format (matches upstream Linux behavior).
    string url = _baseUrl + "/" + commandStr;
    if (!extra.empty()) url += "/" + extra;

    // Diagnostic detail at DEBUG level only — visible after pressing [L] in the
    // dashboard. The secret itself is never logged: logs get pasted into chats
    // and bug reports, and the secret is what lets this node claim its payouts.
    if (command == KEEP_ALIVE) {
        log->addMessage("PSP keepalive REQUEST: url=" + url, Log::DEBUG);
        log->addMessage("PSP keepalive REQUEST body: address=" + address +
                        "&peerId=" + peerId +
                        "&visible=" + (_visible ? std::string("v") : std::string("h")) +
                        "&secret=" + (_secretCode.empty() ? std::string("(none)") : std::string("(set)")), Log::DEBUG);
    }

    std::string response;
    long status = 0;
    auto send = [&]() {
        std::string reply = CurlHandler::post(url, {{"address", address},
                                              {"peerId", peerId},
                                              {"visible", (_visible ? "v" : "h")},
                                              {"secret", _secretCode}},
                                              PSP_SERVER_TIMEOUT_MS, PSP_SERVER_MAX_BYTES);   //upstream 20f498d: never wait forever on a pool server
        status = CurlHandler::lastHttpStatus();   //thread-local: read on the thread that sent it
        return reply;
    };
    try {
        //a keepalive is retried through a blink in the connection; a report runs on whatever thread
        //called it (possibly the chain analyzer), so it gets one try
        response = (command == KEEP_ALIVE) ? withRetry(send, _keepRunning) : send();
    } catch (const std::exception& e) {
        if (command != KEEP_ALIVE) throw;
        noteKeepaliveResult(false, "FAILED - could not reach " + url + ": " + std::string(e.what()) + connectionHint(e.what()));
        return;
    }

    if (command == KEEP_ALIVE) {
        // The server's `keepalive` endpoint always returns
        //   {"error":"unsubscribe failed will time out anyways"}
        // for both successful and unsuccessful keepalives — confirmed by direct
        // curl from a working Linux node that DOES receive payments. The text
        // is misleading; treat it as the expected OK response and only flag
        // anything else as an actual problem.
        const std::string expectedOk = "unsubscribe failed will time out anyways";
        bool responseOk = (response.find(expectedOk) != std::string::npos);

        log->addMessage("PSP keepalive RESPONSE: HTTP " + std::to_string(status) + " " + forLog(response), Log::DEBUG);
        if (responseOk) {
            // Use _baseUrl, not the hardcoded ipfs.digiassetx.com, so users
            // running their own DigiAssetPoolServer see it reflected here.
            log->addMessage("Reported online to " + _baseUrl + " (server id: " +
                            peerId + ")", Log::DEBUG);
        }
        noteKeepaliveResult(responseOk, "returned UNEXPECTED response: " + describePoolReply(status, response));
        if (responseOk) {
            answerStorageChallenge(response, peerId);
            proveIdentity(response, peerId, address);
        }
    }

    //update the bad list
    updateBadList();
}
/**
 * Returns true if assetId is on the pool's bad list. Refreshes the cached bad
 * list from the server (updateBadList) when it is older than 20 minutes, then
 * checks membership.
 */
bool mctrivia::isAssetBad(const std::string& assetId) {
    //make sure bad list is populated(there are known bad assets so an empty list means we have not checked yet)
    unsigned int currentTime = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    bool needsRefresh;
    {
        std::lock_guard<std::mutex> lock(_badListMutex);   // read _badTime under the lock (no torn read)
        needsRefresh = (currentTime - _badTime > 1200);
    }
    if (needsRefresh) updateBadList();   // takes _badListMutex itself - must NOT be holding it here

    //see if assetIndex in bad list
    std::lock_guard<std::mutex> lock(_badListMutex);
    auto it = find(_badAssets.begin(), _badAssets.end(), assetId);
    return it != _badAssets.end();
}
/**
 * Forwards a bad-asset report to the pool server via the REPORT call.
 * @throws exceptionCouldntReport if the server call fails
 */
void mctrivia::_reportAssetBad(const std::string& assetId) {
    //send to server
    try {
        _callServer(REPORT, assetId);
    } catch (...) {
        throw exceptionCouldntReport();
    }
}

/**
 * Fetches /bad.json from the pool server and merges any newly listed bad assets
 * and bad files into the local caches, calling reportAssetBad/reportFileBad
 * (internalOnly) so the node unpins/flags them without re-notifying the server.
 * Only unseen ids are added, so repeated polls don't grow the caches unbounded.
 * Updates _badTime on success; failures are swallowed and logged at DEBUG.
 */
void mctrivia::updateBadList() {
    std::lock_guard<std::mutex> lock(_badListMutex);

    //stamp the attempt, not the success.  This runs on the chain analyzer's thread, and
    //leaving it unstamped on failure meant an unreachable pool server was retried on every
    //single issuance - each one paying the full timeout before the block could finish
    _badTime = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());

    try {
        //make curl request
        const string url = _baseUrl + "/bad.json";
        //Bounded (upstream 20f498d): this runs on the chain analyzer's thread via isAssetBad,
        //so an unresponsive pool server used to stall the whole node on the next issuance.
        string readBuffer = CurlHandler::get(url, PSP_SERVER_TIMEOUT_MS, PSP_SERVER_MAX_BYTES);

        //convert to json object
        Json::Value root;
        Json::Reader reader;
        if (!reader.parse(readBuffer, root)) return;

        //save bad assets. Upstream had an unconditional second push_back after
        //this loop body that caused _badAssets to grow unbounded on every poll.
        //Now: only push if we haven't seen it before, same as _badFiles should do.
        for (const Json::Value& value: root["assets"]) {
            string assetId = value.asString();
            if (find(_badAssets.begin(), _badAssets.end(), assetId) == _badAssets.end()) {
                reportAssetBad(assetId, true);
                _badAssets.push_back(assetId);
            }
        }

        //save bad files (same fix as above)
        for (const Json::Value& value: root["cids"]) {
            string cid = value.asString();
            if (find(_badFiles.begin(), _badFiles.end(), cid) == _badFiles.end()) {
                reportFileBad(cid, true);
                _badFiles.push_back(cid);
            }
        }

    } catch (const exception& e) {
        Log* log = Log::GetInstance();
        log->addMessage("Could not refresh the bad asset list from ipfs.digiassetx.com.  "
                        "Retrying in 20 minutes",
                        Log::DEBUG);
    }
}
/**
 * Forwards a bad-file report to the pool server via the REPORT call.
 * @throws exceptionCouldntReport if the server call fails
 */
void mctrivia::_reportFileBad(const string& cid) {
    //send to server
    try {
        _callServer(REPORT, cid);
    } catch (...) {
        throw exceptionCouldntReport();
    }
}

mctrivia::Health mctrivia::getRegistrationHealth() {
    std::lock_guard<std::mutex> lk(_healthMutex);
    return _registrationHealth;
}
mctrivia::Health mctrivia::getPermanentFetchHealth() {
    std::lock_guard<std::mutex> lk(_healthMutex);
    return _permanentFetchHealth;
}
bool mctrivia::getPayoutsEnabled() {
    std::lock_guard<std::mutex> lk(_healthMutex);
    return _payoutsEnabledKnown && _payoutsEnabled;
}
std::string mctrivia::getDailyPayoutStr() {
    std::lock_guard<std::mutex> lk(_healthMutex);
    return _daily;
}

// Stub metadata processor — never actually reached because the concrete
// mctrivia::serializeMetaProcessor returns "" unconditionally. Kept so the
// abstract base class can still be concretely satisfied at link time.
mctriviaMetaProcessor::mctriviaMetaProcessor(const string& /*serializedData*/, unsigned int poolIndex) : PermanentStoragePoolMetaProcessor(poolIndex) {
    _poolIndex = poolIndex;
}

bool mctriviaMetaProcessor::_shouldPinFile(const std::string& /*name*/, const std::string& /*mimeType*/, const std::string& /*cid*/) {
    return false;
}
