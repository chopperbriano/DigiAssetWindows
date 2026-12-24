//
// Embedded web server for DigiAsset Core
// Based on web/main.cpp — serves the web UI via Boost Beast HTTP
//
// Implementation of the node's built-in HTTP file server. Runs a single-threaded
// Boost Beast accept loop that answers HTTP GET requests by streaming static
// files (HTML/CSS/JS/JSON/images) from the web/ tree, plus source and RPC-method
// files from src/. Used by the node so operators can open the local dashboard in
// a browser. Also exposes a helper to look up the node's external IP.
//

#include "WebServer.h"
#include "AppMain.h"
#include "Config.h"
#include "CurlHandler.h"
#include "Database.h"           // DigiDollarSummary + the DigiDollar getters
#include "DigiAssetConstants.h" // DIGIDOLLAR_ACTIVATION_HEIGHT
#include "DigiByteCore.h"
#include "IPFS.h"   // complete type needed for the liveness getters below
#include "Log.h"
#include "utils.h"  // toDecimalString for the display-only amount fields
#include "NodeStats.h"
#include "RangeOverflowStatus.h"
#include "Version.h"
#include <jsoncpp/json/value.h>
#include <jsoncpp/json/writer.h>

// Use real Boost Beast headers (not the stub in src/boost/)
// The NuGet Boost include path must come before src/ in CMakeLists
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cctype>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <mutex>
#ifdef _WIN32
#include <windows.h>   // GetModuleFileNameW (after Boost, which brings in winsock2 first)
#endif
#include <sys/stat.h>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

// ---- Helpers ----------------------------------------------------------------

// How long /api/digidollar.json reuses an answer it built.
static const int DIGIDOLLAR_JSON_CACHE_SECONDS = 15;

// True if the named path exists on disk (any type). Used both to locate the
// web root at construction and to resolve request targets to files.
static bool fileExistsLocal(const std::string& fileName) {
    struct stat buffer {};
    return (stat(fileName.c_str(), &buffer) == 0);
}

// Maps a file path's extension to an HTTP Content-Type. Recognises the handful
// of types the web UI serves; anything unknown is served as an opaque download,
// never as HTML a browser would run.
static std::string getMimeType(const std::string& path) {
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".html") return "text/html";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".css") return "text/css";
    if (path.size() >= 3 && path.substr(path.size() - 3) == ".js") return "application/javascript";
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".json") return "application/json";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".png") return "image/png";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".svg") return "image/svg+xml";
    return "application/octet-stream";
}

// True for a Host header naming this machine's loopback: localhost (or a
// *.localhost name), 127.x.x.x or [::1], with or without a port. Empty (an
// HTTP/1.0 client with no Host) is allowed: a browser always sends one.
static bool isLoopbackHost(std::string host) {
    if (host.empty()) return true;
    for (char& c: host) c = (char) std::tolower((unsigned char) c);
    if (host.rfind("[::1]", 0) == 0) return host.size() == 5 || host[5] == ':';
    size_t colon = host.find(':');
    if (colon != std::string::npos) host = host.substr(0, colon);
    if (host == "localhost") return true;
    if (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0) return true;
    if (host.rfind("127.", 0) == 0) {
        for (char c: host) if (!(std::isdigit((unsigned char) c) || c == '.')) return false;
        return true;
    }
    return false;
}

// ---- WebServer implementation -----------------------------------------------

// Reads the "webport" setting (default 8090) from the config file, then locates
// the web/ and src/ roots by trying candidate relative paths and keeping the
// first whose index.html exists (build-output layout, repo root, or one level
// up). Does not start the server thread.
WebServer::WebServer(const std::string& configFile) {
    Config config(configFile);
    _port = static_cast<unsigned short>(config.getInteger("webport", 8090));

    // Locate web/ from the EXECUTABLE's folder, never the working directory. The
    // old CWD-relative "../../../web/" resolved to C:\web for a node started in
    // C:\DigiAssetWindows, a folder any local account can create - and whatever
    // it held was served as the dashboard on localhost:8090, with same-origin
    // access to /api/status.json.
    //   installed:  <exe dir>/web/
    //   dev build:  <repo>/build/src/Release/<exe> -> <repo>/web/, and only when
    //               <repo>/CMakeLists.txt exists, i.e. it really is a checkout.
    std::filesystem::path exeDir = std::filesystem::current_path();
#ifdef _WIN32
    {
        wchar_t buf[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) exeDir = std::filesystem::path(buf).parent_path();
    }
#endif
    std::filesystem::path repo = exeDir.parent_path().parent_path().parent_path();
    std::error_code fec;
    if (std::filesystem::exists(exeDir / "web" / "index.html", fec)) {
        _webRoot = (exeDir / "web").string() + "/";
        _srcRoot = (exeDir / "src").string() + "/";
    } else if (std::filesystem::exists(repo / "CMakeLists.txt", fec) &&
               std::filesystem::exists(repo / "web" / "index.html", fec)) {
        _webRoot = (repo / "web").string() + "/";
        _srcRoot = (repo / "src").string() + "/";
    } else {
        _webRoot = (exeDir / "web").string() + "/";   // missing: requests 404
        _srcRoot = (exeDir / "src").string() + "/";
    }
}

WebServer::~WebServer() {
    stop();
}

// Spawns the serverLoop thread. Returns immediately if already running.
void WebServer::start() {
    if (_running) return;
    _stopRequested = false;
    _thread = std::thread(&WebServer::serverLoop, this);
}

// Requests the accept loop to exit and blocks until the thread joins. The loop
// spends its time blocked in acceptor.accept(), so simply setting the flag isn't
// enough — we also make a throwaway loopback connection to wake that accept()
// call. It then returns, the loop observes _stopRequested, and exits promptly
// instead of hanging until the next real request arrives.
void WebServer::stop() {
    _stopRequested = true;
    if (_running) {
        try {
            net::io_context ioc{1};
            tcp::socket s{ioc};
            tcp::endpoint ep{net::ip::make_address("127.0.0.1"), _port};
            beast::error_code ec;
            s.connect(ep, ec); // best-effort nudge; ignore errors (loop exits on the flag anyway)
        } catch (...) {}
    }
    if (_thread.joinable()) {
        _thread.join();
    }
    _running = false;
}

// This node's public IP: publicip= from config.cfg when set (a box with several public
// IPs reaches ipify from one it is not published at), otherwise the outbound address.
std::string WebServer::getExternalIP() {
    std::string configured = IPFS::configuredPublicIp();
    if (!configured.empty()) return configured;
    return getOutboundIP();
}

// Returns the address outbound traffic leaves from. The first call looks it up from
// api.ipify.org (5s timeout) as before. After that the value is refreshed on a background
// thread - every 10 minutes, every minute while it is "unknown" - so the dashboard's
// External IP and port checks follow a home router that came back from a reboot with a
// new IP. It used to be fetched once per run: a new IP was never noticed, and a lookup
// that failed at start-up (node started while the router was still rebooting) left
// "unknown" until the app was restarted. The pool keepalive always looked it up afresh.
std::string WebServer::getOutboundIP() {
    std::shared_ptr<OutboundIpState> st = _outboundIp;
    std::lock_guard<std::mutex> lk(st->m);
    if (!st->fetched) {
        try {
            st->ip = CurlHandler::get("http://api.ipify.org", 5000);
            // Trim whitespace/newlines
            while (!st->ip.empty() && (st->ip.back() == '\n' || st->ip.back() == '\r' || st->ip.back() == ' ')) {
                st->ip.pop_back();
            }
        } catch (...) {}
        if (st->ip.empty()) st->ip = "unknown";
        st->fetched = true;
        st->checkedAt = std::chrono::steady_clock::now();
        return st->ip;
    }
    auto every = (st->ip == "unknown") ? std::chrono::minutes(1) : std::chrono::minutes(10);
    if (!st->refreshing && !_stopRequested && std::chrono::steady_clock::now() - st->checkedAt >= every) {
        st->refreshing = true;
        //detached and holding its own reference to the state: stop() never waits on a
        //lookup (all three services can take 45s to fail while the connection is down)
        std::thread([st]() {
            //the same three services the pool keepalive uses; keeps the last good address
            //while all of them fail
            std::string ip;
            try {
                ip = IPFS::getOutboundIP();
            } catch (...) {}
            std::string before;
            {
                std::lock_guard<std::mutex> lk2(st->m);
                before = st->ip;
                if (!ip.empty()) st->ip = ip;
                st->checkedAt = std::chrono::steady_clock::now();
                st->refreshing = false;
            }
            if (!ip.empty() && !before.empty() && before != "unknown" && ip != before) {
                Log::GetInstance()->addMessage("External IP changed from " + before + " to " + ip +
                                               " (router restarted, or a new address from the ISP)");
            }
        }).detach();
    }
    return st->ip;
}

// ---- DigiDollar -----------------------------------------------------------
// Everything here is best-effort: a node with trackdigidollar=0, or one still
// running the activation backfill, has nothing meaningful to report and must
// not fail the whole /status response over it.
//
// "indexed" is the field the UI needs most. Straight after upgrading, a node
// legitimately sits at supply=0 / no price while it rewinds and re-scans, and
// showing that as "$0.00 supply" would look like a broken node rather than one
// that is still working. indexed=false means "don't trust these numbers yet".
//
// Its own function so /api/digidollar.json can build just this part instead of the
// whole status snapshot (which makes RPC calls to DigiByte Core and the wallet).
static Json::Value digiDollarStatusJson() {
    Json::Value dd;
    dd["activationHeight"] = DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT;
    dd["indexed"] = false;
    dd["available"] = false;
    // With trackdigidollar=0 the index never catches up, so without this the
    // UI would show "indexing" forever. Ask the analyzer what it actually loaded.
    AppMain* app = AppMain::GetInstance();
    ChainAnalyzer* ddAnalyzer = app->getChainAnalyzerIfSet();
    dd["tracking"] = ddAnalyzer ? ddAnalyzer->shouldTrackDigiDollar() : true;
    try {
        Database* ddb = app->getDatabase();
        if (ddb != nullptr) {
            unsigned int ddSync = ddb->getDigiDollarSyncHeight();
            bool indexed = (ddSync >= DigiAssetConstants::DIGIDOLLAR_ACTIVATION_HEIGHT);
            dd["indexed"] = indexed;
            dd["syncHeight"] = ddSync;

            DigiDollarSummary s = ddb->getDigiDollarSummary();
            dd["supplyCents"] = static_cast<Json::UInt64>(s.supply);
            dd["supply"] = utils::toDecimalString(s.supply, 2);
            dd["holders"] = s.holders;
            dd["collateralSats"] = static_cast<Json::UInt64>(s.collateral);
            dd["collateral"] = utils::toDecimalString(s.collateral, 8);
            dd["vaults"] = s.vaults;

            //price 0 means "no oracle commitment seen yet", which is NOT the same
            //as a price of zero - keep them distinguishable for the UI.
            if (s.price > 0) {
                dd["microUSDPerDGB"] = static_cast<Json::UInt64>(s.price);
                dd["usdPerDGB"] = static_cast<double>(s.price) / 1e6;
                dd["hasPrice"] = true;
                //The summary carries the price but not who signed it. Fetch the
                //commitment itself for the participant count, the epoch, and the
                //height it was seen at - "price $0.004216 from 7 oracles" is a far
                //more trustworthy statement than the number on its own. Best
                //effort: a missing commitment must not cost us the price we
                //already have.
                try {
                    DigiDollarRate rate = ddb->getCurrentDigiDollarRate();
                    dd["oracles"] = rate.participants;
                    dd["priceEpoch"] = rate.epoch;
                    dd["priceHeight"] = rate.height;
                    dd["priceTime"] = rate.time;
                } catch (...) {
                    //price known but commitment detail unavailable
                }
            } else {
                dd["hasPrice"] = false;
            }
            dd["available"] = indexed;
        }
    } catch (const std::exception& e) {
        dd["error"] = e.what();
    } catch (...) {
        dd["error"] = "unavailable";
    }
    return dd;
}

// Assembles the live node-status snapshot served at /api/status.json. Pulls from
// the same null-safe AppMain singletons the console dashboard reads, so the
// browser dashboard and the terminal dashboard always agree. Every subsystem is
// optional: a not-yet-wired analyzer/db/core reports zero/false rather than
// erroring, so this is safe to call at any point in the process lifetime.
std::string WebServer::statusJson() {
    AppMain* app = AppMain::GetInstance();
    Json::Value root;

    root["product"] = getProductVersionString();
    root["buildVersion"] = getVersionString();
    root["upstream"] = getUpstreamVersionString();

    // ---- Sync -------------------------------------------------------------
    ChainAnalyzer* analyzer = app->getChainAnalyzerIfSet();
    int syncState = analyzer ? analyzer->getSync() : ChainAnalyzer::STOPPED;
    unsigned int syncHeight = analyzer ? analyzer->getSyncHeight() : 0;

    // Chain tip via DigiByte Core is a synchronous RPC; tolerate it being down.
    unsigned int chainTip = 0;
    DigiByteCore* dgb = app->getDigiByteCoreIfSet();
    if (dgb) {
        try { chainTip = static_cast<unsigned int>(dgb->getBlockCount()); } catch (...) {}
    }
    if (chainTip == 0) chainTip = syncHeight; // fallback so progress isn't NaN

    std::string statusText;
    int blocksBehind = 0;
    bool synced = false;
    if (syncState == ChainAnalyzer::SYNCED) { statusText = "Fully Synced"; synced = true; }
    else if (syncState == ChainAnalyzer::STOPPED) { statusText = "Stopped"; }
    else if (syncState == ChainAnalyzer::INITIALIZING) { statusText = "Initializing"; }
    else if (syncState == ChainAnalyzer::REWINDING) { statusText = "Rewinding (fork detected)"; }
    else if (syncState == ChainAnalyzer::BUSY) { statusText = "Optimizing indexes"; }
    else { blocksBehind = -syncState; statusText = "Syncing"; }

    double progress = 0.0;
    if (chainTip > 0 && syncHeight > 0) {
        progress = static_cast<double>(syncHeight) / static_cast<double>(chainTip);
        if (progress > 1.0) progress = 1.0;
    }

    Json::Value sync;
    sync["state"] = syncState;
    sync["status"] = statusText;
    sync["synced"] = synced;
    sync["height"] = static_cast<Json::UInt>(syncHeight);
    sync["chainTip"] = static_cast<Json::UInt>(chainTip);
    sync["blocksBehind"] = blocksBehind;
    sync["progress"] = progress;
    root["sync"] = sync;

    // ---- Assets -----------------------------------------------------------
    Database* db = app->getDatabaseIfSet();
    Json::Value assets;
    assets["count"] = db ? static_cast<Json::UInt64>(db->getAssetCountOnChain()) : 0;
    assets["topIndex"] = db ? static_cast<Json::UInt64>(db->getMaxAssetIndex()) : 0;
    Json::Value recent(Json::arrayValue);
    if (db) {
        try {
            auto last = db->getLastAssetsIssued(8);
            for (const auto& a : last) {
                Json::Value item;
                item["assetIndex"] = static_cast<Json::UInt64>(a.assetIndex);
                item["assetId"] = a.assetId;
                item["height"] = static_cast<Json::UInt>(a.height);
                recent.append(item);
            }
        } catch (...) {}
    }
    assets["recent"] = recent;
    root["assets"] = assets;

    // ---- Range-transfer overflow repair (win.159): state + the exploited assets' totals ----
    root["rangeOverflowFix"] = RangeOverflowStatus::toJson();

    // ---- IPFS / bitswap + coverage (cached in NodeStats by the dashboard) --
    auto snap = NodeStats::instance().snapshot();
    Json::Value ipfs;
    // Live reachability, not "an IPFS object was constructed". The old
    // pointer-null test latched true at startup and could never go false, so
    // this reported connected=true with the daemon stopped. "probed" lets a
    // client tell "not asked yet" from "asked, and it's down". Same source the
    // dashboard reads, so the console and this JSON can't disagree.
    IPFS* ipfsPtr = app->getIPFSIfSet();
    ipfs["configured"] = (ipfsPtr != nullptr);
    ipfs["probed"] = (ipfsPtr != nullptr) && ipfsPtr->hasProbedApi();
    ipfs["connected"] = (ipfsPtr != nullptr) && ipfsPtr->isApiReachable();
    Json::Value bitswap;
    bitswap["probed"] = snap.bitswapProbed;
    bitswap["available"] = snap.bitswapAvailable;
    bitswap["blocksSent"] = static_cast<Json::UInt64>(snap.blocksSent);
    bitswap["dataSent"] = static_cast<Json::UInt64>(snap.dataSent);
    bitswap["blocksPerMin"] = snap.blocksPerMin;
    ipfs["bitswap"] = bitswap;

    root["digidollar"] = digiDollarStatusJson();
    root["ipfs"] = ipfs;

    Json::Value coverage;
    coverage["checked"] = snap.coverageChecked;
    coverage["tracked"] = static_cast<Json::UInt>(snap.coverageTracked);
    coverage["have"] = static_cast<Json::UInt>(snap.coverageHave);
    coverage["missing"] = static_cast<Json::UInt>(
            snap.coverageTracked > snap.coverageHave ? snap.coverageTracked - snap.coverageHave : 0);
    root["coverage"] = coverage;

    // ---- Services ---------------------------------------------------------
    Json::Value services;
    services["digibyteCore"] = (dgb != nullptr);
    services["database"] = (db != nullptr);

    Json::Value rpc;
    rpc["online"] = (app->getRpcServerIfSet() != nullptr);
    unsigned int rpcPort = 14024;
    try { Config cfg("config.cfg"); rpcPort = static_cast<unsigned int>(cfg.getInteger("rpcassetport", 14024)); } catch (...) {}
    rpc["port"] = static_cast<Json::UInt>(rpcPort);
    services["rpc"] = rpc;

    Json::Value web;
    web["port"] = static_cast<Json::UInt>(_port);
    web["running"] = _running.load();
    services["web"] = web;
    root["services"] = services;

    // ---- DigiByte Core: chain / network / wallet (throttled cache) --------
    // Core RPCs are synchronous; cache the result for a few seconds so a 3s
    // browser poll (or several open tabs) doesn't hammer Core.
    {
        Json::Value coreInfo;
        bool doFetch = false;
        {
            std::lock_guard<std::mutex> lk(_coreMutex);
            auto since = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - _lastCoreFetch).count();
            if (dgb && (!_coreCached || since >= 6.0)) {
                doFetch = true;
                _lastCoreFetch = std::chrono::steady_clock::now(); // claim before fetch (race guard)
            } else {
                coreInfo = _coreCache;
            }
        }
        if (doFetch) {
            Json::Value fresh = buildCoreInfo(dgb);
            std::lock_guard<std::mutex> lk(_coreMutex);
            _coreCache = fresh;
            _coreCached = true;
            coreInfo = fresh;
        }
        root["digibyte"] = coreInfo;
    }

    // ---- Pool + payouts (mirrored from the dashboard via NodeStats) -------
    Json::Value pool;
    pool["probed"] = snap.poolProbed;
    pool["reachable"] = snap.poolReachable;
    pool["nodesOnline"] = static_cast<Json::UInt>(snap.poolNodesOnline);
    pool["server"] = snap.poolServer;
    pool["status"] = snap.poolStatus;      // e.g. "Hosting pool files"
    pool["payment"] = snap.paymentStatus;  // e.g. "active" / "registered (no payouts yet)"
    root["pool"] = pool;

    Json::Value payout;
    payout["address"] = snap.payoutAddress;
    payout["balance"] = snap.payoutBalance;
    root["payout"] = payout;

    // ---- Node identity ----------------------------------------------------
    Json::Value node;
    node["externalIP"] = getExternalIP();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - _startTime).count();
    node["uptimeSeconds"] = static_cast<Json::UInt64>(uptime);
    root["node"] = node;

    Json::StreamWriterBuilder wb;
    wb["indentation"] = ""; // compact single-line JSON
    return Json::writeString(wb, root);
}

// Builds the "digibyte" object from DigiByte Core: chain + network + wallet.
// Every RPC is individually guarded so a locked/absent wallet or a Core that
// went down mid-poll yields partial data instead of failing the whole status.
Json::Value WebServer::buildCoreInfo(DigiByteCore* dgb) {
    Json::Value o;
    if (!dgb) return o;
    const Json::Value emptyParams(Json::arrayValue);

    try {
        Json::Value bi = dgb->sendcommand("getblockchaininfo", emptyParams);
        if (bi.isObject()) {
            if (bi.isMember("chain")) o["chain"] = bi["chain"];
            if (bi.isMember("blocks")) o["blocks"] = bi["blocks"];
            if (bi.isMember("headers")) o["headers"] = bi["headers"];
            if (bi.isMember("difficulty")) o["difficulty"] = bi["difficulty"];
            if (bi.isMember("verificationprogress")) o["verificationProgress"] = bi["verificationprogress"];
            if (bi.isMember("size_on_disk")) o["sizeOnDiskBytes"] = bi["size_on_disk"];
            if (bi.isMember("pruned")) o["pruned"] = bi["pruned"];
        }
    } catch (...) {}

    try {
        Json::Value ni = dgb->sendcommand("getnetworkinfo", emptyParams);
        if (ni.isObject()) {
            if (ni.isMember("connections")) o["connections"] = ni["connections"];
            if (ni.isMember("subversion")) o["subversion"] = ni["subversion"];
            if (ni.isMember("protocolversion")) o["protocolVersion"] = ni["protocolversion"];
            if (ni.isMember("version")) o["coreVersion"] = ni["version"];
        }
    } catch (...) {}

    // Wallet is optional (Core may run with no wallet, or a locked/encrypted one).
    Json::Value wallet;
    try {
        Json::Value wi = dgb->sendcommand("getwalletinfo", emptyParams);
        if (wi.isObject() && wi.isMember("balance")) {
            wallet["loaded"] = true;
            wallet["name"] = wi.get("walletname", "");
            wallet["balance"] = wi["balance"];
            wallet["unconfirmed"] = wi.get("unconfirmed_balance", 0);
            wallet["immature"] = wi.get("immature_balance", 0);
            wallet["txCount"] = wi.get("txcount", 0);
            bool encrypted = wi.isMember("unlocked_until");
            wallet["encrypted"] = encrypted;
            // unlocked_until == 0 => encrypted + currently locked; >0 => unlocked.
            wallet["locked"] = encrypted && wi["unlocked_until"].asInt64() == 0;
        } else {
            wallet["loaded"] = false;
        }
    } catch (...) {
        wallet["loaded"] = false;
    }
    o["wallet"] = wallet;

    return o;
}

// Background-thread body. Binds a TCP acceptor on 0.0.0.0:_port and serves
// requests synchronously, one at a time: reject non-GET methods and targets that
// are empty, non-absolute, or contain ".." (path-traversal guard); otherwise map
// the target to a file under _srcRoot (for /src/ and /rpc/ prefixes) or _webRoot,
// appending index.html for directory targets. Serves the file with a
// content-type from getMimeType, or 404 if missing. On any exception (e.g. bind
// failure) it logs a warning and retries the whole bind after 2s, unless a stop
// was requested. Clears _running on exit.
void WebServer::serverLoop() {
    Log* log = Log::GetInstance();
    _running = true;

    while (!_stopRequested) {
        try {
            net::io_context ioc{1};
            tcp::acceptor acceptor{ioc, {net::ip::make_address("127.0.0.1"), _port}}; //loopback only - local docs UI; was 0.0.0.0 (audit low)

            log->addMessage("Web Server listening on port " + std::to_string(_port));

            while (!_stopRequested) {
                tcp::socket socket{ioc};

                // Set a short timeout so we can check _stopRequested periodically
                acceptor.accept(socket);

                // Bound how long ONE client can hold this single-threaded server.
                // Without a timeout, a client that connects and sends nothing (a
                // slowloris or a stuck browser tab) parks the only server thread
                // forever in http::read and the whole dashboard goes dark. (B-NET1)
#ifdef _WIN32
                DWORD wsTimeout = 10000; // ms
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wsTimeout), sizeof(wsTimeout));
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&wsTimeout), sizeof(wsTimeout));
#else
                struct timeval wsTimeout; wsTimeout.tv_sec = 10; wsTimeout.tv_usec = 0;
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const void*>(&wsTimeout), sizeof(wsTimeout));
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const void*>(&wsTimeout), sizeof(wsTimeout));
#endif

                // Read request
                beast::flat_buffer buffer;
                http::request<http::string_body> req;
                beast::error_code ec;
                http::read(socket, buffer, req, ec);
                if (ec) continue;

                // Build response
                http::response<http::string_body> res;
                res.version(req.version());
                res.set(http::field::server, BOOST_BEAST_VERSION_STRING);

                if (req.method() != http::verb::get) {
                    res.result(http::status::bad_request);
                    res.set(http::field::content_type, "text/html");
                    res.body() = "Unknown HTTP-method";
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    continue;
                }

                std::string target(req.target());

                // DNS rebinding guard. A web page on any site can point its own
                // host name at 127.0.0.1 and then read this server as same-origin,
                // payout address and wallet balances included. The browser still
                // sends that site's name as Host, so answer only loopback names.
                // /api/digidollar.json is exempt: it is public chain data, and a
                // pool box serves it through Caddy under the pool's own domain.
                if (target.rfind("/api/digidollar.json", 0) != 0 && !isLoopbackHost(std::string(req[http::field::host]))) {
                    res.result(http::status::forbidden);
                    res.set(http::field::content_type, "text/plain");
                    res.body() = "Open the console at http://localhost:" + std::to_string(_port) + "/";
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    continue;
                }

                if (target.empty() || target[0] != '/' || target.find("..") != std::string::npos) {
                    res.result(http::status::bad_request);
                    res.set(http::field::content_type, "text/html");
                    res.body() = "Illegal request-target";
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    continue;
                }

                // Live node-status API. Loopback-only (the acceptor binds
                // 127.0.0.1), read-only, and never cached so the dashboard can
                // poll it. Matches a leading prefix so a cache-busting query
                // string (/api/status.json?t=123) still resolves here.
                if (target.rfind("/api/status.json", 0) == 0) {
                    std::string json;
                    try {
                        json = statusJson();
                    } catch (const std::exception& e) {
                        json = std::string("{\"error\":\"") + e.what() + "\"}";
                    } catch (...) {
                        json = "{\"error\":\"unknown\"}";
                    }
                    res.result(http::status::ok);
                    res.set(http::field::content_type, "application/json");
                    res.set(http::field::cache_control, "no-store");
                    res.body() = json;
                    res.keep_alive(req.keep_alive());
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    socket.shutdown(tcp::socket::shutdown_send, ec);
                    continue;
                }

                // Public DigiDollar summary. Deliberately its OWN endpoint rather
                // than letting callers proxy /api/status.json: that response carries
                // the payout address, payout balance, wallet balances and external
                // IP, none of which may be published. This returns chain-derived
                // DigiDollar figures only - all of it already public on-chain data -
                // so a pool box can safely expose it through Caddy for its landing
                // page. Add nothing node-identifying here.
                if (target.rfind("/api/digidollar.json", 0) == 0) {
                    //Public, so anyone can call it as fast as they like: build only the
                    //DigiDollar figures (it used to build the whole status snapshot, RPC
                    //calls to DigiByte Core included, and throw the rest away) and reuse the
                    //answer for a few seconds. The figures change once a block at most.
                    static std::mutex ddCacheMutex;
                    static std::string ddCacheJson;
                    static std::chrono::steady_clock::time_point ddCacheAt{};
                    std::string json;
                    {
                        std::lock_guard<std::mutex> ddLock(ddCacheMutex);
                        auto now = std::chrono::steady_clock::now();
                        if (ddCacheJson.empty() || (now - ddCacheAt >= std::chrono::seconds(DIGIDOLLAR_JSON_CACHE_SECONDS))) {
                            try {
                                Json::Value out = digiDollarStatusJson();
                                //sync height is useful context for "is this node caught up",
                                //but it is node state rather than chain state - drop it.
                                out.removeMember("syncHeight");
                                Json::StreamWriterBuilder w;
                                w["indentation"] = "";
                                ddCacheJson = Json::writeString(w, out);
                            } catch (...) {
                                ddCacheJson = "{\"error\":\"unavailable\"}";
                            }
                            ddCacheAt = now;
                        }
                        json = ddCacheJson;
                    }
                    res.result(http::status::ok);
                    res.set(http::field::content_type, "application/json");
                    res.set(http::field::cache_control, "public, max-age=" + std::to_string(DIGIDOLLAR_JSON_CACHE_SECONDS));
                    //served through a reverse proxy onto a public site
                    res.set(http::field::access_control_allow_origin, "*");
                    res.body() = json;
                    res.keep_alive(req.keep_alive());
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    socket.shutdown(tcp::socket::shutdown_send, ec);
                    continue;
                }

                // Resolve file path
                std::string path;
                if (target.substr(0, 5) == "/src/") {
                    path = _srcRoot + target.substr(1); // strip leading /
                } else if (target.substr(0, 5) == "/rpc/") {
                    path = _srcRoot + "RPC/Methods/" + target.substr(5);
                    if (!fileExistsLocal(path)) {
                        path = _webRoot + target.substr(1);
                    }
                } else {
                    path = _webRoot + target.substr(1);
                }
                if (target.back() == '/') {
                    path += "index.html";
                }

                // Read file.  Only a regular file: on Windows a name like /CON or /COM1 opens a
                // device, and reading the console blocked this single server thread for good.
                std::error_code fsErr;
                bool regularFile = std::filesystem::is_regular_file(std::filesystem::path(path), fsErr);
                std::ifstream is;
                if (regularFile) is.open(path, std::ifstream::binary);
                if (!regularFile || !is) {
                    res.result(http::status::not_found);
                    res.set(http::field::content_type, "text/plain"); //the path is echoed: never as HTML
                    res.body() = "The resource '" + target + "' was not found.";
                    res.prepare_payload();
                    http::write(socket, res, ec);
                    continue;
                }

                std::string content((std::istreambuf_iterator<char>(is)), std::istreambuf_iterator<char>());
                res.result(http::status::ok);
                res.set(http::field::content_type, getMimeType(path));
                // Static assets were served with NO cache header, which lets a browser
                // cache index.html heuristically and effectively forever. The result:
                // after updating the node you keep seeing the OLD console, while the
                // version badge reads the NEW build - because that comes from
                // /api/status.json, which is no-store. Every web change silently
                // required a manual hard refresh that nobody knew to do.
                //
                // "no-cache" does NOT mean don't cache; it means revalidate before
                // use. The browser still keeps the file and we still answer most
                // requests cheaply, but a console shipped in a new release is picked
                // up on the next normal reload. This matters for the /rpc/*.html docs
                // too - the console fetches those with cache:'force-cache'.
                res.set(http::field::cache_control, "no-cache");
                res.body() = content;
                res.keep_alive(req.keep_alive());
                res.prepare_payload();
                http::write(socket, res, ec);

                socket.shutdown(tcp::socket::shutdown_send, ec);
            }
        } catch (const std::exception& e) {
            if (!_stopRequested) {
                log->addMessage(std::string("Web Server error: ") + e.what(), Log::WARNING);
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        }
    }
    _running = false;
}
