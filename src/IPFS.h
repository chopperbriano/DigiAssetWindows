//
// Created by mctrivia on 15/06/23.
//
// IPFS: the node's controller/worker for talking to a local IPFS (Kubo) node
// over its HTTP API (default http://localhost:5001/api/v0/). It runs on its own
// background thread (Threaded) that pulls queued jobs out of the Database and
// executes them: downloading (cat) DigiAsset content, and pinning/unpinning
// CIDs for the Permanent Storage Pool. Callers submit work asynchronously
// (callOnDownload with a preregistered callback, or a promise/sync variant) or
// synchronously (isPinned/getSize/downloadFile). It also provides pure helpers
// (sha256<->CID conversion, CID/URL validation, a hard-coded "known lost" CID
// skip list) and getPeerId(), which derives this node's public multiaddr so the
// pool server can dial it. Used by both the node and pool-server deployables.
//

#ifndef DIGIASSET_CORE_IPFS_H
#define DIGIASSET_CORE_IPFS_H

#include "DigiAssetRules.h"
#include "DigiByteCore_Types.h"
#include "Threaded.h"
#include <atomic>
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <sqlite3.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

/**
 * cid,extra,content,failed
 */
using IPFSCallbackFunction = std::function<void(const std::string&, const std::string&, const std::string&, bool)>;


/**
 * IPFS controller. Inherits Threaded: its worker loop (mainFunction) drains the
 * Database job queue. Configuration (node URL, timeouts, parallelism) is read
 * from the config file in the constructor.
 */
class IPFS : public Threaded {

private:
    const static std::vector<std::string> _knownLostCID;
    std::string _nodePrefix = "http://localhost:5001/api/v0/";

    //cache of cids pinned on the node so isPinned never blocks the callers(the chain
    //analyzer asks for every pool issuance it processes - one HTTP round trip each was
    //enough to stall sync 400x when the ipfs daemon was busy)
    mutable std::set<std::string> _pinnedCache;
    mutable std::mutex _pinnedCacheMutex;
    mutable bool _pinnedCacheLoaded = false;

    // --- Live API reachability --------------------------------------------
    // Whether the local IPFS daemon is answering RIGHT NOW. Maintained by every
    // request that passes through _command(), plus an idle heartbeat, so it can
    // go back to false when the daemon dies.
    //
    // This exists because callers used to infer "IPFS is up" from
    // AppMain::getIPFSIfSet() != nullptr, which only proves an IPFS object was
    // constructed at startup and can never become false again - the dashboard
    // showed "IPFS: Connected" while its own bitswap probe simultaneously
    // reported "IPFS API unreachable".
    //
    // mutable + atomic: the sync getters (isPinned/getSize/addFile/getPeerId)
    // and _command() itself are const, and these are read from the dashboard
    // and web-server threads while the worker thread writes them. Same reason
    // _pinnedCache below is mutable.
    mutable std::atomic<bool> _apiProbed{false};      //has any call completed yet?
    mutable std::atomic<bool> _apiReachable{false};   //last known state
    mutable std::atomic<int64_t> _apiLastOkMs{0};     //steady_clock ms of last success
    mutable std::atomic<int64_t> _apiLastTryMs{0};    //steady_clock ms of last heartbeat attempt

    // Record the outcome of an API call. Only an actual success proves the node
    // is up, and only an explicit connect failure proves it is down - anything
    // else (HTTP error, malformed JSON, a pin that timed out after 20 minutes)
    // leaves the flag untouched rather than guessing.
    void _markApiUp() const;
    void _markApiDown() const;
    // Called from the worker loop when there are no jobs. With nothing flowing,
    // no other call would refresh the flag and it would go stale, so this fires
    // one cheap "version" request at most every 30s.
    void _heartbeatIfIdle() const;

    ///timeout times are in seconds
    unsigned int _timeoutPin = 1200;
    unsigned int _timeoutDownload = 3600;
    unsigned int _timeoutRetry = 3600;
    ///applies to the requests that only ask the local node a question - pin/ls, id, and reading
    ///content the node has already pinned.  Anything that may have to fetch from the network
    ///asks for _timeoutDownload or _timeoutPin instead.  Without a limit here a wedged daemon
    ///held on to whichever thread called it, and some of those calls are made while an rpc
    ///request is being answered
    unsigned int _timeoutCommand = 30;
    unsigned int _maxParallel = 10;

    ///a node with a dead or wedged ipfs daemon hits these paths once per asset, so the
    ///warnings are throttled - the point is to make the reason visible, not to bury the log
    static const unsigned int WARNING_REPEAT_SECONDS = 60;
    mutable std::atomic<long long> _lastTimeoutWarning{0};
    mutable std::atomic<long long> _lastOfflineWarning{0};
    static bool _shouldWarn(std::atomic<long long>& lastWarning);
    // How long a download that IPFS dropped mid-request waits before it is tried again.
    static const unsigned int DROPPED_DOWNLOAD_RETRY_MS = 60000;
    // How far past its maxTime callOnDownloadSync waits for the worker to report before it
    // gives up on its own.
    static const unsigned int SYNC_DOWNLOAD_GRACE_MS = 2000;
    ///peer count + queue depth appended to a timeout warning, so the log says whether the
    ///daemon is cut off or the content just has no provider
    std::string _timeoutContext() const;

    // Worker-thread body: pops one queued IPFS job (download/pin/unpin) from the
    // Database, executes it against the local node, then removes the job and
    // fires its callback. Sleeps briefly when the queue is empty.
    void mainFunction() override;
    // Parses the /id JSON response and returns its "Addresses" list.
    static std::vector<std::string> extractAddresses(const std::string& idString);
    // Pull the bare "ID" field from the /id JSON response (the local
    // node's own peerId, e.g. "12D3KooW..." or "Qm..."). Returns empty
    // string if the field is missing or the JSON is malformed.
    static std::string extractIdField(const std::string& idString);

    //TestHelpers
    // Low-level HTTP POST to the local node's API (url = _nodePrefix + command).
    // Returns the response body, or saves it to outputPath when given (binary
    // download). Translates Curl timeout/connection errors into IPFS exceptions.
    // maxBytes caps an in-memory response (0 = no cap); a bigger one throws exceptionTooLarge.
    std::string
    _command(const std::string& command, const std::map<std::string, std::string>& data = {}, unsigned int timeout = 0, const std::string& outputPath = "", size_t maxBytes = 0) const;


public:
    // Largest file the node reads into memory with cat for a download job or a sync download:
    // asset metadata, vote labels, domain and pool JSON. Real metadata is a few KB (issuance
    // tools store it raw, which caps it at 2MB); without a limit a CID pointing at a
    // multi-GB file would be buffered whole by a 24/7 process. Pins don't read the content
    // and downloadFile streams to disk, so neither is affected.
    static const size_t IPFS_METADATA_MAX_BYTES = 4 * 1024 * 1024;

    // Returns this node's public IP: publicip= from config.cfg when set, otherwise what the
    // external IP-echo services see (getOutboundIP).
    static std::string getIP();
    // The address our outbound traffic leaves from, as api.ipify.org / icanhazip.com see it.
    // Throws when none of them answers.
    static std::string getOutboundIP();
    // publicip= in config.cfg: the IP this node is published at.  Needed when the box's
    // outbound traffic leaves from a different address than the one forwarded to it (several
    // public IPs, 1:1 NAT, a VPN): without it the address sent to the pool, the port check and
    // [F] all use the outbound address.  Returns false (and keeps the old value) for anything
    // that is not an IPv4/IPv6 address; "" clears it.
    static bool setPublicIp(const std::string& ip);
    static std::string configuredPublicIp();
    // ipfsswarmport= / digibyteport= in config.cfg: the ports this node's IPFS swarm and
    // DigiByte P2P listen on and are forwarded to.  Default 4001 / 12024; only changed (by
    // setup-digiasset.ps1 -Mode SetPorts) when two nodes share one router.  The port check,
    // [F]'s announce list and findPublicAddress use these instead of assuming the defaults.
    static const int DEFAULT_SWARM_PORT = 4001;
    static const int DEFAULT_DIGIBYTE_PORT = 12024;
    // Reads a port setting: "" gives defaultPort (valid), 1..65535 gives that port, anything
    // else gives defaultPort with valid set false so the caller can warn.  Spaces and
    // surrounding quotes are ignored.
    static int parsePortSetting(const std::string& value, int defaultPort, bool& valid);
    // Setters ignore anything outside 1..65535 (returning false) and keep the old value.
    static bool setSwarmPort(int port);
    static int swarmPort();
    static bool setDigiBytePort(int port);
    static int digiBytePort();
    // Chooses the best multiaddr from the node's advertised addresses that a
    // remote peer can dial: prefers a direct TCP address containing our WAN IP,
    // then a p2p-circuit relay address, then falls back to substituting our IP
    // into a local address. When several qualify, prefers the configured swarm
    // port (swarmPort()), then the lowest port.
    static std::string findPublicAddress(const std::vector<std::string>& addresses, const std::string& ip);
    // Loads IPFS settings from configFile and, unless runStart is false, starts
    // the worker thread.
    IPFS(const std::string& configFile, bool runStart = true);
    ~IPFS() override;

    ///aborts in flight http requests to the ipfs node before joining the job threads -
    ///a pin or download can legitimately block for many minutes and shutdown shouldn't
    ///wait for them.  Aborted jobs look like timeouts so they stay queued in the
    ///database and resume on next start.
    void stop() override;

    //helpers
    // Converts a 256-bit SHA256 hash into the base32 CIDv1 of raw data encoded
    // with that hash (valid only for raw-mode data up to ~2MB).
    static std::string sha256ToCID(BitIO& hash);
    // Same as above but takes the hash as a hex string.
    static std::string sha256ToCID(const std::string& hash);
    // Converts a CID back into the hex SHA256 hash it encodes.
    static std::string cidToSha256(const std::string& cid);
    // True if url starts (case-insensitively) with "ipfs://" and the remainder
    // is a valid CID.
    static bool isIPFSurl(const std::string& url);
    // Strips the "ipfs://" prefix and returns the CID; throws if not an IPFS url.
    static std::string getCID(const std::string& url);
    // True if the CID is in the hard-coded "known lost" skip list.
    static bool isLostCID(const std::string& cid);
    // Cheap sanity check that a CID is non-empty and fully alphanumeric.
    static bool isValidCID(const std::string& cid);

    //called by initializing code
    // Registers a named callback (via the Database) so it can be referenced by
    // symbol when queuing download jobs.
    static void registerCallback(const std::string& callbackSymbol, const IPFSCallbackFunction& callback);

    //async requests
    // Queues a download and runs the preregistered callbackSymbol when done.
    // Jobs sharing a non-empty sync value run in order; if the CID is already
    // pinned and sync is empty the callback may run immediately/inline.
    void callOnDownload(const std::string& cid, const std::string& sync, const std::string& extra,
                        const std::string& callbackSymbol, unsigned int maxTime = 0);
    // Queues a download and returns a future resolved with the content (or an
    // exception). Resolves immediately if the CID is already pinned.
    std::future<std::string>
    callOnDownloadPromise(const std::string& cid, const std::string& sync = "", unsigned int maxTime = 0);
    // Blocking download: waits on callOnDownloadPromise's future and returns the content.
    std::string callOnDownloadSync(const std::string& cid, const std::string& sync = "", unsigned int maxTime = 0);
    // Queues a pin job. maxSize: 0 = don't pin, 1 = pin regardless of size,
    // >1 = pin only if the object is smaller than that many bytes.
    void pin(const std::string& cid, unsigned int maxSize = 1); //1 is any size
    // Queues an unpin job for the CID.
    void unpin(const std::string& cid);

    //synchronous requests
    // Blocking check of whether the local node has the CID pinned.
    bool isPinned(const std::string& cid) const;
    // Blocking query of an object's cumulative size in bytes (object/stat).
    unsigned int getSize(const std::string& cid) const;
    // Blocking read of bytes [offset, offset+length) of a file. Used to answer
    // a pool's storage challenge, so callers check isPinned first: this must
    // never be the node fetching a file it does not hold. Throws on failure.
    std::string catRange(const std::string& cid, uint64_t offset, uint64_t length) const;
    // Signs `data` with this node's libp2p key (kubo key/sign, key "self") and
    // returns the multibase signature. A pool uses it to confirm the node really
    // is the IPFS id it registers under. Throws if kubo can't sign (kubo older
    // than 0.25, or the API is down).
    std::string signWithPeerKey(const std::string& data) const;
    // Blocking download of a CID to filePath; optionally pins it first (used for
    // startup files that must be present).
    void downloadFile(const std::string& cid, const std::string& filePath, bool pinAlso = false);
    // Adds content to the local IPFS node (optionally pinning it) and returns
    // the resulting CID.
    std::string addFile(const std::string& content, bool pinFile = true) const;
    // Returns this node's dialable multiaddr (peerId) for the pool server, using
    // getIP + the /id response filtered to addresses that are actually ours.
    std::string getPeerId() const;

    //liveness
    // True once we have actually learned something about the daemon (one call
    // has succeeded or failed to connect). Lets callers show "checking..."
    // instead of claiming the node is down before the first request.
    bool hasProbedApi() const { return _apiProbed.load(std::memory_order_relaxed); }
    // Whether the local IPFS API answered most recently. This is real
    // reachability - NOT "an IPFS object exists" - so it becomes false when the
    // daemon stops and true again when it comes back.
    bool isApiReachable() const { return _apiReachable.load(std::memory_order_relaxed); }


    /*
    ███████╗██████╗ ██████╗  ██████╗ ██████╗ ███████╗
    ██╔════╝██╔══██╗██╔══██╗██╔═══██╗██╔══██╗██╔════╝
    █████╗  ██████╔╝██████╔╝██║   ██║██████╔╝███████╗
    ██╔══╝  ██╔══██╗██╔══██╗██║   ██║██╔══██╗╚════██║
    ███████╗██║  ██║██║  ██║╚██████╔╝██║  ██║███████║
    ╚══════╝╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝ ╚═╝  ╚═╝╚══════╝
     */
    // Base class for all IPFS errors; prefixes messages with "IPFS Exception: ".
    class exception : public std::exception {
    protected:
        std::string _lastErrorMessage;
        mutable std::string _fullErrorMessage;

    public:
        explicit exception(const std::string& message = "Unknown") : _lastErrorMessage(message) {}

        virtual const char* what() const noexcept override {
            _fullErrorMessage = "IPFS Exception: " + _lastErrorMessage;
            return _fullErrorMessage.c_str();
        }
    };

    // Thrown when a request exceeds its allotted time.
    class exceptionTimeout : public exception {
    public:
        explicit exceptionTimeout()
            : exception("Timeout") {}
    };

    // Thrown when a supplied CID fails validation.
    class exceptionInvalidCID : public exception {
    public:
        explicit exceptionInvalidCID(const std::string& cid = "")
            : exception(cid.empty() ? "Invalid CID Provided" : cid + " is not a valid CID") {}
    };

    // Thrown when the local IPFS node cannot be reached (likely down).
    class exceptionNoConnection : public exception {
    public:
        explicit exceptionNoConnection()
            : exception("IPFS Node Likely Down") {}
    };

    // Thrown when the IPFS node answers with an HTTP error: a definite "no" (bad CID, pin
    // refused, ...), unlike a timeout or a dropped connection, so retrying gets the same answer.
    class exceptionRefused : public exception {
    public:
        explicit exceptionRefused(long status)
            : exception("IPFS node refused the request (HTTP " + std::to_string(status) + ")") {}
    };

    // Thrown when a file is larger than the caller allowed (see IPFS_METADATA_MAX_BYTES).
    class exceptionTooLarge : public exception {
    public:
        explicit exceptionTooLarge()
            : exception("File too large") {}
    };
};


#endif //DIGIASSET_CORE_IPFS_H
