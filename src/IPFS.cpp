//
// Created by mctrivia on 15/06/23.
//
// Implementation of the IPFS controller (see IPFS.h). Contains the background
// worker loop that executes queued download/pin/unpin jobs against the local
// Kubo node's HTTP API, the async/sync request entry points, the pure CID and
// URL helpers, the hard-coded "known lost" CID skip list, and the peer-address
// discovery logic used by getPeerId() to advertise this node to the pool.
//

#include "IPFS.h"
#include "AppMain.h"
#include "Config.h"
#include "CurlHandler.h"
#include "Database.h"
#include "Log.h"
#include <atomic>
#include <cctype>
#include <fstream>
#include <mutex>
#include <iostream>
#include <regex>
#include <unordered_set>

using namespace std;
using namespace chrono;


///This is a list of CID we happen to know have been lost to time.  To save time we won't bother looking for these.
///If anyone ever finds any of these please let us know so we can pin and remove from the list.
///This list must be in alphabetical order
const std::vector<std::string> IPFS::_knownLostCID = {
        "bafkreiabavnsbsrrlfgisxcgmd7ontytbyh2ilruux7gjfc2hzi4qa5vxy",
        "bafkreiaefjrafwopa4skec2ks3345qkkrgokut6ojvzmufrxu6voubxel4",
        "bafkreiamu6dvkns57pyy7ahuuirtuivshwjwimn5p35cc5zshkvqbna4hy",
        "bafkreianpe4ru6qo27rvv6nom3hamrfzdfljet5gnp2ui6cvagymlwypuy",
        "bafkreib5elfpb43h57cdply5yxweqktsz4ocmrvsidtxffehgfemgi5hwi",
        "bafkreib74tvcm2sd2th5xxop4cont3fxncg75gnnd4dj4ulypn6w5zlh7q",
        "bafkreibc7epd3jpuzg5i2bkdwotiase6qgomlrby6l2gar5cmmye3jpope",
        "bafkreibodwn2cvf6axsfjoung2wfzcq62nayponfnmaxy7bxvmpx7hqqjq",
        "bafkreibsziw2nmgfin5pgxdjzua6yiq3plyp7kya4haxnnra5kla2mdkyu",
        "bafkreibziyku5zy2pdehywvfiynw5o5whdghowhzbwul7psskx3nfc3w4e",
        "bafkreic42xxy2rhziizosvrsitc6ktbiw6gsbxc355kd3g5x2bzibubgse",
        "bafkreic4etklteiiikqrk4yfpofhv2vj6n3m2nqyucwpp2hbupwm3tioxy",
        "bafkreic6xez3wmv3xfjzlpyi22t2vkrs3kgqmvh2bvpqgxv2q36ulkr7em",
        "bafkreidjxv2jwj4ye7ts7f3o3i2q5uxuoiyczwbofu7l5g6qr74yrd5l5i",
        "bafkreidkis7kzj6ymwl247mxhu7ggi334y6lkw3gtxf7q3pstl2rkbsxxq",
        "bafkreie4zpsvel5kdjvg7nu6b7btnddhabmkwekfr36y57wepkb5xhrfn4",
        "bafkreiemvr6co2j6njnfrbdz5nkdtjxlge5wfszycquuukxsdsl3scduvy",
        "bafkreieq4vf22xsxmkch57e6ki4xp7opznnnu3cskbphxaw65lh7qmlici",
        "bafkreiesdfqhnoxtpphota7f32yhtroqwuxguqfotjmuvto3bv34li2hne",
        "bafkreif4adzecnprye3klsz7yim7zrqhdikdlhrv75uk5z2jnlvwkqe2ui",
        "bafkreifdp4xmaz6ymjakya7lfjhmzwf267z4coijhe362ukd5fdzdq37ya",
        "bafkreificfukeremoic7uenn75njz42i2eorcznzyqp2wfyla4c23fgou4",
        "bafkreig4ebwjbzqwvgdqi6fxyjel4h7ysgrylpglvctfw56r3p2d6abnvq",
        "bafkreigs522vgiqvsr66qclwdlhoiubz3mgtewxxqom7ebfntnc6oary3i",
        "bafkreihedtic7vpwogtetqhuhpc4ujbousv3oaimxcshs5e2iyarvr7btq",
        "bafkreihglxkvgwkgw7qzr2qg5s7ctientywybvntnb64lp4s5jv5hj7srm",
        "bafkreihpexqyn25gicpfn73sggqtmz5mxk6tambf2wbjs2ydqchylzon44",
        "bafkreihvwi6b6xxedihdqolm46i5e5znol6hiiv6h6irlx2wqgealv454a"};

/*
 ██████╗ ██████╗ ███╗   ██╗███████╗████████╗██████╗ ██╗   ██╗ ██████╗████████╗██╗ ██████╗ ███╗   ██╗
██╔════╝██╔═══██╗████╗  ██║██╔════╝╚══██╔══╝██╔══██╗██║   ██║██╔════╝╚══██╔══╝██║██╔═══██╗████╗  ██║
██║     ██║   ██║██╔██╗ ██║███████╗   ██║   ██████╔╝██║   ██║██║        ██║   ██║██║   ██║██╔██╗ ██║
██║     ██║   ██║██║╚██╗██║╚════██║   ██║   ██╔══██╗██║   ██║██║        ██║   ██║██║   ██║██║╚██╗██║
╚██████╗╚██████╔╝██║ ╚████║███████║   ██║   ██║  ██║╚██████╔╝╚██████╗   ██║   ██║╚██████╔╝██║ ╚████║
 ╚═════╝ ╚═════╝ ╚═╝  ╚═══╝╚══════╝   ╚═╝   ╚═╝  ╚═╝ ╚═════╝  ╚═════╝   ╚═╝   ╚═╝ ╚═════╝ ╚═╝  ╚═══╝
*/
/**
 * Constructor. Reads IPFS settings (node URL prefix, pin/download/retry
 * timeouts, parallel-job count) from configFile, applying defaults for anything
 * absent, and starts the worker thread unless runStart is false.
 */
IPFS::IPFS(const string& configFile, bool runStart) {
    Config config(configFile);
    //todo check _nodePrefix works before setting
    _nodePrefix = config.getString("ipfspath", "http://localhost:5001/api/v0/");
    _timeoutPin = config.getInteger("ipfstimeoutpin", 1200);
    _timeoutDownload = config.getInteger("ipfstimeoutdownload", 3600);
    _timeoutRetry = config.getInteger("ipfstimeoutretry", 3600);
    _timeoutCommand = config.getInteger("ipfstimeoutcommand", 30);
    setMaxParallels(config.getInteger("ipfsparallel", 10));
    if (runStart) start();
}

IPFS::~IPFS() {
    stop();
}

void IPFS::stop() {
    //in flight requests can block for up to the pin/download timeout(minutes) and
    //Threaded::stop() waits for every job thread - cut the requests short instead.
    //Interrupted jobs fail like timeouts: still queued in the db, resumed on restart
    CurlHandler::abortAllTransfers(true);
    Threaded::stop();
    CurlHandler::abortAllTransfers(false);
}

/*
████████╗██╗  ██╗██████╗ ███████╗ █████╗ ██████╗
╚══██╔══╝██║  ██║██╔══██╗██╔════╝██╔══██╗██╔══██╗
   ██║   ███████║██████╔╝█████╗  ███████║██║  ██║
   ██║   ██╔══██║██╔══██╗██╔══╝  ██╔══██║██║  ██║
   ██║   ██║  ██║██║  ██║███████╗██║  ██║██████╔╝
   ╚═╝   ╚═╝  ╚═╝╚═╝  ╚═╝╚══════╝╚═╝  ╚═╝╚═════╝
*/
/**
 * Worker-thread body, invoked repeatedly by the Threaded base class. Pulls the
 * next queued IPFS job from the Database; if none, sleeps 100ms and returns.
 * Skips (and removes) jobs for invalid or known-lost CIDs. Otherwise it either
 * pins/unpins the CID (honoring the optional max-size limit in extra) or
 * downloads it (cat) subject to the download timeout and the metadata size cap.
 * A job whose deadline has already passed fails without being tried. On a
 * non-final download failure it re-queues the job for a later retry (leaving
 * the callback unfired); on the final attempt (the job's own deadline is
 * shorter than the download timeout) or a permanent failure it removes the job
 * and invokes the job's callback with the content and a failed flag.
 */
void IPFS::mainFunction() {
    //get next job if there is one
    Database* db = AppMain::GetInstance()->getDatabase();
    unsigned int jobIndex;
    string cid;
    string sync;
    string extra;
    unsigned int maxSleep; //ms
    IPFSCallbackFunction callback;
    string callbackSymbol;
    db->getNextIPFSJob(jobIndex, cid, sync, extra, maxSleep, callback, callbackSymbol);
    static atomic<int64_t> lastJobSeenMs{0};
    int64_t nowMs = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now().time_since_epoch()).count();
    if (jobIndex == 0) {
        //no waiting jobs so pause before checking again. While idle
        //nothing else touches the API, so refresh the liveness flag here or it
        //would stay stuck at its last value (self-throttled to one call/30s).
        _heartbeatIfIdle();
        //100ms while work is arriving; after 10 idle seconds, 1s. Every parallel slot
        //(ipfsparallel, default 10) runs this, so a fixed 100ms meant ~100 job-table
        //queries and as many new threads a second on a node with nothing to do
        bool longIdle = nowMs - lastJobSeenMs.load() > 10000;
        this_thread::sleep_for(chrono::milliseconds(longIdle ? 1000 : 100));
        return;
    }
    lastJobSeenMs = nowMs;

    //check if it is a known bad cid
    if (!isValidCID(cid) || isLostCID(cid)) {
        //since this can only happen do to the repin sql statement pinning stuff that should not have been pinned just remove the job
        db->removeIPFSJob(jobIndex, sync, callbackSymbol);
        return;
    }

    //download the cid
    string content;
    bool failed = false;
    if (sync == "pin") {
        try {
            //already pinned: every start re-queues a pin for every file, and asking kubo
            //again costs a round trip each (or a full timeout when kubo is busy)
            //check if max size exceeded
            if (!isPinned(cid) && (
                    extra.empty() ||              //no restrictions
                    (getSize(cid) < stoul(extra)) //within restrictions
            )) {
                _command("pin/add/" + cid, {}, _timeoutPin * 1000);
                std::lock_guard<std::mutex> lock(_pinnedCacheMutex);
                _pinnedCache.insert(cid);
            }
        } catch (...) {
            //don't worry about failed pin (timeout, size check failure, etc.)
        }
    } else if (sync == "unpin") {
        try {
            //check if max size exceeded
            if (
                    extra.empty() ||              //no restrictions
                    (getSize(cid) < stoul(extra)) //within restrictions
            ) {
                _command("pin/rm/" + cid, {}, _timeoutPin * 1000);
                std::lock_guard<std::mutex> lock(_pinnedCacheMutex);
                _pinnedCache.erase(cid);
            }
        } catch (...) {
            //don't worry about failed unpin
        }
    } else {
        //figure out what the max time we should try to download the file for is.
        //maxSleep UINT_MAX means the caller set no deadline of its own(every callOnDownload and
        //pin job), so this gets the full download timeout and keeps retrying.  0 means the
        //caller's deadline has already passed - its promise is waiting on an answer, so fail it
        //now.  (0 used to be read as "no deadline": the job got the full hour and, on a
        //timeout, was paused without its callback, leaving the rpc call waiting forever.)
        unsigned int timeout = _timeoutDownload * 1000;
        bool lastTry = false;
        if (maxSleep < timeout) {
            timeout = maxSleep;
            lastTry = true;
        }

        //download the file
        if (lastTry && (timeout == 0)) {
            failed = true;
        } else {
            try {
                //capped: this is asset metadata, and the whole of it is held in memory
                content = _command("cat/" + cid, {}, timeout, "", IPFS_METADATA_MAX_BYTES);
            } catch (const exceptionTooLarge& e) {
                //permanent - retrying would fetch the same oversized file again
                failed = true;
            } catch (const exceptionRefused& e) {
                //kubo's definite answer(a malformed CID, ...) - asking again gets the same one
                failed = true;
            } catch (const exceptionTimeout& e) {
                if (!lastTry) {
                    db->pauseIPFSSync(jobIndex, sync, _timeoutRetry * 1000);
                    return; //don't remove job or make callback
                }
                failed = true;
            } catch (const std::exception& e) {
                //IPFS went away mid-download (restarted, crashed, "Failed to receive data", or not
                //listening).  Upstream lets this escape: Threaded logs it CRITICAL once per running
                //job, and the job keeps the lock getNextIPFSJob gave it - never retried, never
                //removed, holding up everything queued behind it in the same sync group until the
                //node restarts.  Release it and try again shortly; a restarted IPFS is back in
                //well under a minute.  The failure itself is already in ipfs-failures.log.
                //On the last try there is no "later" - the caller is waiting for an answer.
                if (lastTry) {
                    failed = true;
                } else {
                    if (!stopRequested() && _shouldWarn(_lastOfflineWarning)) {
                        Log::GetInstance()->addMessage(std::string("IPFS dropped a download (") + e.what() +
                                                               ") - it and any others will be retried in " +
                                                               to_string(DROPPED_DOWNLOAD_RETRY_MS / 1000) + " seconds",
                                                       Log::WARNING);
                    }
                    db->pauseIPFSSync(jobIndex, sync, DROPPED_DOWNLOAD_RETRY_MS);
                    return; //don't remove job or make callback
                }
            }
        }
    }

    //remove job
    db->removeIPFSJob(jobIndex, sync, callbackSymbol);

    //execute that functions call back
    callback(cid, extra, content, failed);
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
 * Converts a SHA256 hash to IPFS cid
 * This works for data that was encoded in raw mode only which has a file size limit of 2MB
 * @param hash
 * @return
 */
string IPFS::sha256ToCID(BitIO& hash) {
    if (hash.getLength() != 256) throw out_of_range("Invalid Hash Size");
    const char chars[33] = "abcdefghijklmnopqrstuvwxyz234567";

    //encode binary data
    BitIO data;
    data.appendBits(0x01551220, 32); //header
    data.appendBits(hash);
    data.appendZeros(2);
    data.movePositionToBeginning();

    //encode in base 32
    string output = "b"; //b means base 32
    for (size_t i = 0; i < 58; i++) output.push_back(chars[data.getBits(5)]);
    return output;
}

/**
 * Converts a SHA256 hash to IPFS cid
 * This works for data that was encoded in raw mode only which has a file size limit of 2MB
 * @param hash
 * @return
 */
string IPFS::sha256ToCID(const string& hash) {
    BitIO data = BitIO::makeHexString(hash);
    return sha256ToCID(data);
}

/**
 * Converts an IPFS cid back to the SHA256 hash of the file's content.
 * This is the reverse of sha256ToCID and only works for base32 CIDv1 raw mode cids
 * (the kind created by sha256ToCID and addFile).
 * @param cid - base32 CIDv1 raw cid("b" followed by 58 base32 characters)
 * @return - 64 character hex sha256 of the content
 */
string IPFS::cidToSha256(const string& cid) {
    const string chars = "abcdefghijklmnopqrstuvwxyz234567";
    if ((cid.length() != 59) || (cid[0] != 'b')) throw exceptionInvalidCID(cid);

    //decode base 32
    BitIO data;
    for (size_t i = 1; i < cid.length(); i++) {
        size_t pos = chars.find(cid[i]);
        if (pos == string::npos) throw exceptionInvalidCID(cid);
        data.appendBits(pos, 5);
    }

    //check header is CIDv1, raw codec, sha2-256, 32 byte digest
    data.movePositionToBeginning();
    if (data.getBits(32) != 0x01551220) throw exceptionInvalidCID(cid);

    //return the 32 byte digest
    return data.getHexString(64);
}


/**
 * True if it has been long enough since the last warning of this kind to print another one
 */
bool IPFS::_shouldWarn(std::atomic<long long>& lastWarning) {
    long long now = duration_cast<seconds>(steady_clock::now().time_since_epoch()).count();
    long long last = lastWarning.load();
    if ((last != 0) && (now - last < static_cast<long long>(WARNING_REPEAT_SECONDS))) return false;
    lastWarning.store(now);
    return true;
}

/**
 * Sends a command to the IPFS node and return result
 * @param command - should be in the format cat/cid  should not have a / at beginning
 * @param data
 * @param timeout - max number of mc to allow timeout
 * @param outputPath - if present will treat result as binary data and save it to a file
 * @return
 */
/**
 * Record that the daemon answered. Only called on an actual successful request.
 */
void IPFS::_markApiUp() const {
    _apiLastOkMs.store(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(),
                       std::memory_order_relaxed);
    _apiReachable.store(true, std::memory_order_relaxed);
    _apiProbed.store(true, std::memory_order_relaxed);
}

/**
 * Record that the daemon could not be reached. Only called for a genuine
 * connect failure - see _command() for why a timeout does NOT come here.
 */
void IPFS::_markApiDown() const {
    _apiReachable.store(false, std::memory_order_relaxed);
    _apiProbed.store(true, std::memory_order_relaxed);
}

/**
 * Keep the liveness flag honest while the job queue is empty.
 *
 * Without this the flag would freeze at its last value: with no downloads or
 * pins queued nothing calls the API, so a daemon that died an hour ago would
 * still read as reachable. Fires at most one cheap "version" request every 30s,
 * and only when we haven't already had a success in that window - so a busy
 * node adds no traffic at all. The attempt timestamp is updated separately from
 * the success timestamp so a daemon that is DOWN gets retried every 30s rather
 * than on every 100ms pass of the idle loop.
 */
void IPFS::_heartbeatIfIdle() const {
    int64_t nowMs = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    if (_apiProbed.load(std::memory_order_relaxed) &&
        (nowMs - _apiLastOkMs.load(std::memory_order_relaxed)) < 30000) {
        return; //a real request succeeded recently - nothing to prove
    }
    if ((nowMs - _apiLastTryMs.load(std::memory_order_relaxed)) < 30000) return; //don't hammer a dead daemon
    _apiLastTryMs.store(nowMs, std::memory_order_relaxed);
    try {
        _command("version", {}, 5000); //updates the flag via _markApiUp/_markApiDown
    } catch (...) {
        //flag already recorded; a heartbeat failure is not an error worth raising
    }
}

/**
 * What a bare "did not answer" can't say: whether the daemon is cut off from the
 * network or the content simply has no provider, and how far the queue has backed
 * up behind it. The two look identical from a single timeout but need opposite
 * fixes (check the swarm port / connectivity vs. wait for the content's owner to come back).
 * Only called when a timeout warning is actually emitted (rate-limited), and every
 * probe here is short and failure-tolerant so it can never make things worse.
 */
string IPFS::_timeoutContext() const {
    string peers = "peers: unknown";
    try {
        string reply = CurlHandler::post(_nodePrefix + "swarm/peers", {}, 5000);
        size_t count = 0;
        for (size_t pos = reply.find("\"Peer\""); pos != string::npos; pos = reply.find("\"Peer\"", pos + 6)) count++;
        peers = "peers: " + to_string(count);
        if (count == 0) peers += " - the daemon is not connected to the IPFS network, so nothing can be fetched";
        else if (count < 10) peers += " - very few, check that port " + to_string(swarmPort()) + " is reachable";
        else peers += " - connected, so the content most likely has no reachable provider";
    } catch (...) {
        peers = "peers: daemon did not answer swarm/peers either";
    }
    string queue;
    try {
        Database* db = AppMain::GetInstance()->getDatabaseIfSet();
        if (db) queue = ", IPFS jobs queued: " + to_string(db->getIPFSJobCount());
    } catch (...) {}
    return peers + queue;
}

/**
 * Writes one line per failed request to ipfs-failures.log: time, request, CID, time allowed, reason.
 * The dashboard warning is rate limited to one a minute, and a failed pin was otherwise swallowed
 * without a trace, so there was no way to find out WHICH files keep failing.  Tab separated so it
 * can be grouped by CID: Import-Csv ipfs-failures.log -Delimiter "`t" -Header time,request,cid,allowed,reason
 */
static void splitCommand(const string& command, string& request, string& cid) {
    request = command;
    cid.clear();
    size_t arg = command.find("?arg=");
    if (arg != string::npos) {                    //cat?arg=<cid>&offset=...
        request = command.substr(0, arg);
        size_t end = command.find('&', arg + 5);
        cid = command.substr(arg + 5, (end == string::npos) ? string::npos : end - (arg + 5));
    } else {                                      //pin/add/<cid>, cat/<cid>, pin/rm/<cid>
        size_t slash = command.rfind('/');
        if (slash != string::npos) {
            request = command.substr(0, slash);
            cid = command.substr(slash + 1);
        }
    }
}

static void recordFailure(const string& command, unsigned int timeoutMs, const string& reason) {
    string request, cid;
    splitCommand(command, request, cid);
    string why = reason; //an HTTP error body can span lines, which would break the one-line records
    for (char& c: why) if ((c == '\t') || (c == '\r') || (c == '\n')) c = ' ';
    Log::appendToSideFile("ipfs-failures.log",
                          request + "\t" + cid + "\t" + to_string(timeoutMs / 1000) + "s\t" + why);
}

/**
 * True the first time a request for this CID times out this run, false after. A file nobody
 * on the network has - asset metadata whose creator never published it - times out again on
 * every retry, forever, and filled the dashboard with the same few CIDs. The first timeout
 * per file is a warning; repeats go to DEBUG (every one is still in ipfs-failures.log).
 */
static bool firstTimeoutFor(const string& command) {
    static std::mutex* lock = new std::mutex();                                  //leaked: worker
    static std::unordered_set<string>* seen = new std::unordered_set<string>();  //threads at exit
    string request, cid;
    splitCommand(command, request, cid);
    if (cid.empty()) return true;
    std::lock_guard<std::mutex> lk(*lock);
    if (seen->size() >= 100000) seen->clear(); //bounded; a cleared CID just warns once more
    return seen->insert(cid).second;
}

string IPFS::_command(const string& command, const map<string, string>& data, unsigned int timeout, const string& outputPath, size_t maxBytes) const {
    string url = _nodePrefix + command;
    if (timeout == 0) timeout = _timeoutCommand * 1000; //never wait forever - see _timeoutCommand
    try {
        if (outputPath.empty()) {
            string result = CurlHandler::post(url, data, timeout, maxBytes);
            _markApiUp();
            //kubo reports failures as HTTP errors with a JSON message body.  That body used to be
            //returned as if it were the answer: a refused pin went into the pinned cache (never
            //retried), and a failed cat handed the error text to the metadata callback as the
            //asset's metadata, losing e.g. a domain update for good.
            long status = CurlHandler::lastHttpStatus();
            if ((status < 200) || (status > 299)) throw exceptionRefused(status);
            return result;
        }
        CurlHandler::postDownload(url, outputPath, data, timeout);
        _markApiUp();
    } catch (const CurlHandler::exceptionTooLarge& e) {
        //the daemon answered - it is up; the file is just bigger than this caller accepts
        _markApiUp();
        if (!stopRequested()) recordFailure(command, timeout, e.what());
        throw exceptionTooLarge();
    } catch (const CurlHandler::exceptionTimeout& e) {
        //shutdown aborts every transfer, which arrives here looking exactly like a timeout
        if (!stopRequested()) recordFailure(command, timeout, "no answer in time");
        if (!stopRequested()) {
            if (!firstTimeoutFor(command)) {
                Log::GetInstance()->addMessage(
                        "IPFS node did not answer \"" + command + "\" within " + to_string(timeout / 1000) +
                                " seconds (again - this file has timed out before)",
                        Log::DEBUG);
            } else if (_shouldWarn(_lastTimeoutWarning)) {
                Log::GetInstance()->addMessage(
                        "IPFS node did not answer \"" + command + "\" within " + to_string(timeout / 1000) +
                                " seconds (" + _timeoutContext() + ").  Later timeouts for this file are logged at DEBUG only",
                        Log::WARNING);
            }
        }
        //A timeout is NOT proof the daemon is down - a legitimate pin is allowed
        //20 minutes and a download an hour. Leave the flag alone rather than
        //reporting a healthy-but-busy node as unreachable.
        throw exceptionTimeout();
    } catch (const std::exception& e) {
        //Both spellings are kept: libcurl's wording differs by version, and this fork has
        //seen the "Could not" form in the wild. Upstream only matches "Couldn't".
        if (string(e.what()) == "Couldn't connect to server" ||
            string(e.what()) == "Could not connect to server") {
            if (_shouldWarn(_lastOfflineWarning)) {
                Log::GetInstance()->addMessage("Could not reach the IPFS node at " + _nodePrefix +
                                                       " - asset metadata will not be processed until it is running",
                                               Log::WARNING);
            }
            _markApiDown();
            throw exceptionNoConnection();
        }
        //Any other failure (HTTP error, bad payload, ...) says nothing reliable
        //about reachability, so leave the flag as it was.
        if (!stopRequested()) recordFailure(command, timeout, e.what());
        throw;
    }
    return "";
}


///these are small text responses from third party services, and there are three of them to
///try, so a short limit is right - the point is to move on rather than to succeed
static const unsigned int IP_LOOKUP_TIMEOUT_MS = 15000;

namespace {
    std::mutex& publicIpLock() {
        static std::mutex* m = new std::mutex; //leaked: read from detached threads during exit
        return *m;
    }
    std::string& publicIpValue() {
        static std::string* v = new std::string;
        return *v;
    }
    //the last address getOutboundIP() found, used while the lookup services can't be reached
    std::string& lastOutboundIpValue() {
        static std::string* v = new std::string;
        return *v;
    }
}

bool IPFS::setPublicIp(const string& ip) {
    string v = ip;
    while (!v.empty() && isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
    while (!v.empty() && isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    bool hasDigit = false;
    for (char c: v) {
        if (isdigit(static_cast<unsigned char>(c))) hasDigit = true;
        else if (!isxdigit(static_cast<unsigned char>(c)) && c != '.' && c != ':') return false;
    }
    if (!v.empty() && (!hasDigit || v.size() > 45 ||
                       (v.find('.') == string::npos && v.find(':') == string::npos))) return false;
    lock_guard<mutex> lock(publicIpLock());
    publicIpValue() = v;
    return true;
}

string IPFS::configuredPublicIp() {
    lock_guard<mutex> lock(publicIpLock());
    return publicIpValue();
}

namespace {
    //plain atomics: constant initialised and trivially destructible, so safe from detached
    //threads during exit like the publicip value above
    std::atomic<int> swarmPortValue{IPFS::DEFAULT_SWARM_PORT};
    std::atomic<int> digiBytePortValue{IPFS::DEFAULT_DIGIBYTE_PORT};
}

int IPFS::parsePortSetting(const string& value, int defaultPort, bool& valid) {
    string v = value;
    while (!v.empty() && isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
    while (!v.empty() && isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    valid = true;
    if (v.empty()) return defaultPort;
    valid = false;
    if (v.size() > 5) return defaultPort;
    for (char c: v) {
        if (!isdigit(static_cast<unsigned char>(c))) return defaultPort;
    }
    int port = stoi(v);
    if (port < 1 || port > 65535) return defaultPort;
    valid = true;
    return port;
}

bool IPFS::setSwarmPort(int port) {
    if (port < 1 || port > 65535) return false;
    swarmPortValue = port;
    return true;
}

int IPFS::swarmPort() {
    return swarmPortValue;
}

bool IPFS::setDigiBytePort(int port) {
    if (port < 1 || port > 65535) return false;
    digiBytePortValue = port;
    return true;
}

int IPFS::digiBytePort() {
    return digiBytePortValue;
}

/**
 * Gets this node's public IP: publicip= when configured, else the outbound address.
 */
string IPFS::getIP() {
    string configured = configuredPublicIp();
    if (!configured.empty()) return configured;
    return getOutboundIP();
}

/**
 * Gets the address our outbound traffic leaves from
 */
string IPFS::getOutboundIP() {
    vector<string> ipSources = {
            "https://api.ipify.org/",
            "https://icanhazip.com/",
            "https://api6.ipify.org/"};

    for (const auto& url: ipSources) {
        try {
            //bounded so one unresponsive lookup service does not stop us trying the next
            string ip = CurlHandler::get(url, IP_LOOKUP_TIMEOUT_MS);
            while (!ip.empty() && isspace(static_cast<unsigned char>(ip.back()))) ip.pop_back();
            if (ip.empty()) continue;
            lock_guard<mutex> lock(publicIpLock());
            lastOutboundIpValue() = ip;
            return ip;
        } catch (const std::exception&) {
            //every failure moves on to the next service.  Catching only runtime_error let a
            //timeout (CurlHandler::exceptionTimeout) escape after the FIRST service, which
            //aborted the pool keepalive before it was sent whenever the connection blinked
        }
    }
    //a public IP rarely changes, so a blip in the connection is no reason to stop reporting
    {
        lock_guard<mutex> lock(publicIpLock());
        if (!lastOutboundIpValue().empty()) return lastOutboundIpValue();
    }
    throw exception("could not look up this PC's public IP address (api.ipify.org, icanhazip.com and "
                    "api6.ipify.org all failed) - this PC's internet connection or its DNS is not working");
}

/**
 * From the node's advertised multiaddrs, pick the single best one a remote peer
 * can use to reach this node, given our detected WAN ip. Tries, in order:
 *   Priority 1 - a direct TCP address that already contains our WAN IP
 *                (lowest port if several).
 *   Priority 2 - a routable p2p-circuit relay address, preferring plain-TCP
 *                IPv4, then plain-TCP IPv6, then DNS, then anything else;
 *                loopback/link-local/RFC1918 relays are skipped.
 *   Priority 3 - last resort: substitute our WAN IP into a local ip4/ip6 TCP
 *                address (only works if the port is actually forwarded).
 * Returns the chosen multiaddr, or "" if nothing qualifies.
 */
string IPFS::findPublicAddress(const vector<string>& addresses, const string& ip) {
    // Several candidates: the configured swarm port is the one forwarded to this box (the
    // default 4001 unless the operator moved it, e.g. two nodes behind one router), so it
    // wins; otherwise the lowest port, as before.
    auto pickByPort = [](const vector<string>& candidates) -> string {
        string best;
        int lowest = 65536;
        regex portRegex("tcp/([0-9]*)/");
        for (const auto& addr: candidates) {
            smatch match;
            if (regex_search(addr, match, portRegex) && !match[1].str().empty() && match[1].str().size() <= 5) {
                int port = stoi(match[1].str());
                if (port == swarmPort()) return addr;
                if (port < lowest) {
                    best = addr;
                    lowest = port;
                }
            }
        }
        return best;
    };

    // Priority 1: a real TCP address that already contains our WAN IP.
    // This is the happy path: the node is directly reachable at ip:port.
    {
        vector<string> direct;
        regex tcpRegex(".*tcp.*");
        regex ipRegex(".*" + ip + ".*");
        for (const auto& addr: addresses) {
            if (regex_match(addr, tcpRegex) && regex_match(addr, ipRegex)) {
                direct.push_back(addr);
            }
        }
        if (!direct.empty()) {
            if (direct.size() == 1) return direct[0];
            return pickByPort(direct);
        }
    }

    // Priority 2: a real p2p-circuit relay address. The node is behind NAT
    // but IPFS has negotiated a relay — libp2p peers (including mctrivia's
    // server) can dial the node THROUGH the relay using this exact multiaddr.
    // We never fabricate these; we use them verbatim from the /id response.
    //
    // Preference order within relay addresses:
    //   1. /ip4/PUBLIC/tcp/PORT/p2p/RELAY/p2p-circuit/p2p/SELF  — plain TCP, most universal
    //   2. /ip6/PUBLIC/tcp/PORT/...                              — IPv6 plain TCP
    //   3. /dns4/.../tcp/PORT/...                                — DNS-based (may use TLS/WSS)
    //   4. anything else with /p2p-circuit/ and /tcp/
    // Skip loopback, link-local, and RFC1918 relays (not routable from the internet).
    auto isUnroutableRelay = [](const string& addr) -> bool {
        if (addr.find("/127.0.0.1/") != string::npos) return true;
        if (addr.find("/::1/") != string::npos) return true;
        if (addr.find("/ip4/10.") != string::npos) return true;
        if (addr.find("/ip4/192.168.") != string::npos) return true;
        if (addr.find("/ip4/172.16.") != string::npos) return true;
        if (addr.find("/ip4/172.17.") != string::npos) return true;
        if (addr.find("/ip4/172.18.") != string::npos) return true;
        if (addr.find("/ip4/172.19.") != string::npos) return true;
        if (addr.find("/ip4/172.2") != string::npos) return true;   // 172.20–172.29
        if (addr.find("/ip4/172.30.") != string::npos) return true;
        if (addr.find("/ip4/172.31.") != string::npos) return true;
        if (addr.find("/ip4/169.254.") != string::npos) return true; // link-local
        return false;
    };
    auto isPlainTcpRelay = [](const string& addr) -> bool {
        // Plain TCP = no /tls/, /ws/, /wss/, /quic/, /webtransport/, /webrtc/ segments before /p2p-circuit/
        size_t circuit = addr.find("/p2p-circuit/");
        if (circuit == string::npos) return false;
        string pre = addr.substr(0, circuit);
        if (pre.find("/tls/") != string::npos) return false;
        if (pre.find("/ws/") != string::npos) return false;
        if (pre.find("/wss/") != string::npos) return false;
        if (pre.find("/quic") != string::npos) return false;
        if (pre.find("/webtransport") != string::npos) return false;
        if (pre.find("/webrtc") != string::npos) return false;
        return true;
    };

    vector<string> relayIp4Plain, relayIp6Plain, relayDns, relayOther;
    for (const auto& addr: addresses) {
        if (addr.find("/p2p-circuit/") == string::npos) continue;
        if (addr.find("/tcp/") == string::npos) continue;
        if (isUnroutableRelay(addr)) continue;

        bool plain = isPlainTcpRelay(addr);
        if (addr.rfind("/ip4/", 0) == 0 && plain)       relayIp4Plain.push_back(addr);
        else if (addr.rfind("/ip6/", 0) == 0 && plain)  relayIp6Plain.push_back(addr);
        else if (addr.rfind("/dns", 0) == 0)            relayDns.push_back(addr);
        else                                             relayOther.push_back(addr);
    }
    if (!relayIp4Plain.empty()) return relayIp4Plain.front();
    if (!relayIp6Plain.empty()) return relayIp6Plain.front();
    if (!relayDns.empty())       return relayDns.front();
    if (!relayOther.empty())     return relayOther.front();

    // Priority 3: last-resort fabrication (original behavior). Substitute our
    // WAN IP into a local address. This only works if the swarm port is actually
    // forwarded on the user's router; otherwise the server can't dial back.
    vector<string> possible;
    regex constructRegex("^(.*ip[46]/)([^/]*)/(tcp.*$)");
    smatch match;
    for (const auto& addr: addresses) {
        if (regex_match(addr, match, constructRegex)) {
            possible.push_back(match[1].str() + ip + "/" + match[3].str());
        }
    }
    if (possible.size() == 1) return possible[0];
    return pickByPort(possible);
}

/**
 * Parses the JSON body of an /id response and returns its list of multiaddrs
 * from the "Addresses" field (accepting lowercase "addresses" as a fallback).
 * Returns an empty vector if the JSON is malformed or the field is absent.
 */
vector<string> IPFS::extractAddresses(const string& idString) {
    Json::Value root;
    Json::Reader reader;
    vector<string> addresses;

    if (reader.parse(idString, root)) {
        const Json::Value& addrs = root.isMember("Addresses") ? root["Addresses"] : root["addresses"];
        for (const auto& addr: addrs) {
            addresses.push_back(addr.asString());
        }
    }

    return addresses;
}

/**
 * Parses the /id response and returns the bare "ID" field (this node's own
 * peerId, e.g. "12D3KooW..." or "Qm..."). Accepts lowercase "id" as a
 * fallback. Returns "" if the field is missing or the JSON is malformed.
 */
string IPFS::extractIdField(const string& idString) {
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(idString, root)) return "";
    if (root.isMember("ID") && root["ID"].isString()) return root["ID"].asString();
    if (root.isMember("id") && root["id"].isString()) return root["id"].asString();
    return "";
}


/*
 ██████╗ █████╗ ██╗     ██╗     ██████╗  █████╗  ██████╗██╗  ██╗███████╗
██╔════╝██╔══██╗██║     ██║     ██╔══██╗██╔══██╗██╔════╝██║ ██╔╝██╔════╝
██║     ███████║██║     ██║     ██████╔╝███████║██║     █████╔╝ ███████╗
██║     ██╔══██║██║     ██║     ██╔══██╗██╔══██║██║     ██╔═██╗ ╚════██║
╚██████╗██║  ██║███████╗███████╗██████╔╝██║  ██║╚██████╗██║  ██╗███████║
 ╚═════╝╚═╝  ╚═╝╚══════╝╚══════╝╚═════╝ ╚═╝  ╚═╝ ╚═════╝╚═╝  ╚═╝╚══════╝
 */

void IPFS::registerCallback(const string& callbackSymbol, const IPFSCallbackFunction& callback) {
    Database::registerIPFSCallback(callbackSymbol, callback);
}


/*
██╗███╗   ██╗████████╗███████╗██████╗ ███████╗ █████╗  ██████╗███████╗
██║████╗  ██║╚══██╔══╝██╔════╝██╔══██╗██╔════╝██╔══██╗██╔════╝██╔════╝
██║██╔██╗ ██║   ██║   █████╗  ██████╔╝█████╗  ███████║██║     █████╗
██║██║╚██╗██║   ██║   ██╔══╝  ██╔══██╗██╔══╝  ██╔══██║██║     ██╔══╝
██║██║ ╚████║   ██║   ███████╗██║  ██║██║     ██║  ██║╚██████╗███████╗
╚═╝╚═╝  ╚═══╝   ╚═╝   ╚══════╝╚═╝  ╚═╝╚═╝     ╚═╝  ╚═╝ ╚═════╝╚══════╝
*/
/**
 * Function to download data from IPFS and run a pre registered callback when done.
 * The callback always runs on a job thread, never on the caller's.
 * Is sync provided will always execute all values with the same sync value in order.
 * @param cid - cid of file you want downloaded
 * @param sync - "" to specify order execution does not matter.  all values of same sync value otherwise executed in order added
 * @param extra - any value you want passed to callback
 * @param callbackRegistry - preregistered value with IPFS::registerCallback function
 * @param maxTime - max time in ms to wait for IPFS data before throwing an exception
 */
void IPFS::callOnDownload(const string& cid, const string& sync, const string& extra,
                          const string& callbackRegistry, unsigned int maxTime) {
    //check if no cid
    if (!isValidCID(cid)) return;
    if (isLostCID(cid)) return; //this function never throws errors

    Database* db = AppMain::GetInstance()->getDatabase();

    //Always queue, never run it here.  There used to be a shortcut that fetched the content and
    //ran the callback inline whenever the cid was already pinned, on the theory that local
    //content is instant.  The content is - the callback is not: a storage pool callback sizes
    //every file the metadata links to, and those are fetched from the network one at a time.
    //Since the only callers of this are the chain analyzer processing an issuance, one asset
    //whose linked files nobody is serving stopped the entire node on that block.  The job
    //threads exist for exactly this work, so let them do it
    db->addIPFSJob(cid, sync, extra, maxTime, callbackRegistry);
}


/**
 * Downloads a value from IPFS and returns a promise
 * @param cid - cid of file you want downloaded
 * @param sync - "" to specify order execution does not matter.  all values of same sync value otherwise executed in order added
 * @param maxTime - max time in ms to wait for IPFS data before throwing an exception
 * @return
 */
future<string> IPFS::callOnDownloadPromise(const string& cid, const string& sync, unsigned int maxTime) {
    //check if a known lost CID
    if (!isValidCID(cid)) {
        promise<string> result;
        result.set_exception(std::make_exception_ptr(exceptionInvalidCID(cid)));
        return result.get_future();
    }
    if (isLostCID(cid)) {
        promise<string> result;
        result.set_exception(std::make_exception_ptr(exceptionTimeout()));
        return result.get_future();
    } //well it would have timed out if we had let it

    //check if we can do synchronously quickly
    if (sync.empty() && isPinned(cid)) {
        promise<string> result;
        try {
            string content = _command("cat/" + cid, {}, 0, "", IPFS_METADATA_MAX_BYTES);
            result.set_value(content);
        } catch (...) {
            // If an error occurs, pass it on as thrown.  make_exception_ptr(e) of a
            // std::exception& sliced it to a plain std::exception, so callers catching
            // IPFS::exception (DigiAsset::toJSON, getVoteOptions) never saw it
            result.set_exception(std::current_exception());
        }
        return result.get_future();
    }

    //run asynchronously
    Database* db = AppMain::GetInstance()->getDatabase();
    return db->addIPFSJobPromise(cid, sync, maxTime);
}

/**
 * Downloads a value from IPFS and returns it.  Code execution will stop until download is complete
 * @param cid - cid of file you want downloaded
 * @param sync - "" to specify order execution does not matter.  all values of same sync value otherwise executed in order added
 * @param maxTime - max time in ms to wait for IPFS data before throwing an exception
 *                  (0 = wait as long as it takes)
 * @return
 * Throws IPFS::exceptionTimeout if no answer arrived in time
 */
std::string IPFS::callOnDownloadSync(const string& cid, const string& sync, unsigned int maxTime) {
    future<string> result = callOnDownloadPromise(cid, sync, maxTime);
    if (maxTime > 0) {
        //The worker fails an expired job and fires the callback, but only once it reaches the
        //job: a busy queue, a paused sync group or a database hiccup can delay that well past
        //the deadline. Never wait longer than the caller asked (plus a moment for the worker's
        //own deadline to fire first) - an rpc thread blocked here never answers its client.
        //The job stays queued and settles the abandoned promise harmlessly later.
        if (result.wait_for(chrono::milliseconds(static_cast<uint64_t>(maxTime) + SYNC_DOWNLOAD_GRACE_MS)) != future_status::ready) {
            throw exceptionTimeout();
        }
    }
    return result.get();
}

/**
 * Pins a file
 * @param cid
 * @param maxSize - optional 0=don't pin, 1=pin no matter size, >1 pin only if up to that size(0 an option to allow easy config disabling of download)
 */
void IPFS::pin(const string& cid, unsigned int maxSize) {
    //check if no cid
    if (!isValidCID(cid)) return;                 //just ignore bad cids for pin requests
    if (isLostCID(cid)) throw exceptionTimeout(); //well it would have timed out if we had let it
    if (maxSize == 0) return;                     //skip because set to not pin

    //compute extra
    string extra = (maxSize == 1) ? "" : to_string(maxSize); //if max size is 1 than we don't process the size

    //add type download to database
    Database* db = AppMain::GetInstance()->getDatabase();
    db->addIPFSJob(cid, "pin", extra);
}

void IPFS::unpin(const string& cid) {
    //check if no cid
    if (!isValidCID(cid)) return; //just ignore bad cids for pin requests

    //add type download to database
    Database* db = AppMain::GetInstance()->getDatabase();
    db->addIPFSJob(cid, "unpin");
}



/**
 * Bytes [offset, offset+length) of a file, from the local node. See IPFS.h:
 * the caller has already confirmed the CID is pinned here.
 */
string IPFS::catRange(const string& cid, uint64_t offset, uint64_t length) const {
    if (!isValidCID(cid)) throw exception("Invalid CID for catRange");
    return _command("cat?arg=" + cid + "&offset=" + to_string(offset) + "&length=" + to_string(length));
}

string IPFS::signWithPeerKey(const string& data) const {
    string response = CurlHandler::postFile(_nodePrefix + "key/sign?key=self&ipns-base=b58mh", "file", "message", data, 15000);
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(response, root) || !root.isObject() || !root.isMember("Signature")) {
        throw exception("IPFS could not sign (kubo 0.25 or newer is needed): " + response.substr(0, 200));
    }
    return root["Signature"].asString();
}

bool IPFS::isPinned(const string& cid) const {
    std::lock_guard<std::mutex> lock(_pinnedCacheMutex);

    //one bulk load instead of one HTTP round trip per lookup.  The cache is kept fresh
    //by the pin/unpin job handlers, so the only misses are pins made by OTHER programs
    //sharing the node - for those we just queue a download job which is still correct
    if (!_pinnedCacheLoaded) {
        try {
            string results = _command("pin/ls?type=recursive");
            Json::Value json;
            Json::CharReaderBuilder rbuilder;
            istringstream stream(results);
            string errs;
            if (Json::parseFromStream(rbuilder, stream, &json, &errs) && json.isMember("Keys")) {
                for (const string& key: json["Keys"].getMemberNames()) {
                    _pinnedCache.insert(key);
                }
            }
            _pinnedCacheLoaded = true;
        } catch (...) {
            return false; //node not reachable - treat as not pinned, retry the load next call
        }
    }
    return (_pinnedCache.count(cid) > 0);
}

unsigned int IPFS::getSize(const string& cid) const {
    if (!isValidCID(cid)) throw exceptionInvalidCID(cid);
    if (isLostCID(cid)) throw exceptionTimeout(); //well it would have timed out if we had let it
    //files/stat handles both dag-pb(Qm…) and raw-leaves(bafkrei…) cids.  object/stat was
    //removed in kubo 0.40 so it failed for every cid on modern nodes.
    //This is the one command here that is not a local lookup - working out CumulativeSize walks
    //the whole dag, fetching any block the node does not have, so a large file on a slow link
    //legitimately takes minutes.  It gets the download timeout, not the short command one
    string stats = _command("files/stat?arg=/ipfs/" + cid, {}, _timeoutDownload * 1000);
    Json::Value json;
    Json::CharReaderBuilder rbuilder;
    istringstream s(stats);
    string errs;
    if (!Json::parseFromStream(rbuilder, s, &json, &errs)) throw out_of_range("No size data found");

    if (json.isMember("CumulativeSize") && json["CumulativeSize"].isNumeric()) {
        return json["CumulativeSize"].asUInt();
    }
    // Handle error case
    throw out_of_range("No size data found");
}

/**
 * Synchronously downloads a file.
 * Strongly recommend you pin the file and check it is pinned before using this function since it will cause thread to hang for a long time if not pinned
 * @param cid - cid of file to download
 * @param filePath - location file will be saved
 * @param pinAlso - defaults false.  Set to true for downloading startup files that must be present for program to run
 */
void IPFS::downloadFile(const string& cid, const string& filePath, bool pinAlso) {
    if (!isValidCID(cid)) throw exceptionInvalidCID(cid);
    if (isLostCID(cid)) throw exceptionTimeout(); //well it would have timed out if we had let it
    //this is the one caller that legitimately waits a long time(bootstrap files), so it asks
    //for the pin/download timeouts instead of the short default every other command gets
    if (pinAlso) {
        _command("pin/add/" + cid, {}, _timeoutPin * 1000);
        std::lock_guard<std::mutex> lock(_pinnedCacheMutex);
        _pinnedCache.insert(cid);
    }
    _command("cat?arg=" + cid, {}, _timeoutDownload * 1000, filePath);
}

/**
 * Synchronously adds content to the IPFS node and returns its cid.
 * The file is stored in raw mode with a sha2-256 hash so the returned cid is always a
 * base32 CIDv1 that can be converted to/from the content's sha256 with cidToSha256/sha256ToCID.
 * This is the storage mode DigiAsset issuance metadata must use(the sha256 gets encoded on chain).
 * @param content - the file content to add(2MB max, raw mode limit)
 * @param pinFile - defaults true.  Pin so the content is not garbage collected
 * @return - cid of the added content
 */
string IPFS::addFile(const string& content, bool pinFile) const {
    if (content.empty()) throw exception("Can not add empty content to IPFS");
    if (content.length() > 2096896) throw exception("Content too large.  Raw mode has a 2MB limit");

    //upload as multipart form data(chunker set to the maximum ipfs allows so the content is
    //always a single raw block, which keeps cid == sha256(content))
    string url = _nodePrefix + "add?raw-leaves=true&cid-version=1&hash=sha2-256&chunker=size-2096896&pin=" +
                 (pinFile ? "true" : "false");
    string response;
    try {
        response = CurlHandler::postFile(url, "file", "file", content, _timeoutPin * 1000);
    } catch (const CurlHandler::exceptionTimeout& e) {
        throw exceptionTimeout();
    } catch (const std::exception& e) {
        if (string(e.what()) == "Couldn't connect to server") throw exceptionNoConnection();
        throw;
    }

    //parse response({"Name":"file","Hash":"b...","Size":"..."})
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(response, root) || !root.isObject() || !root.isMember("Hash")) {
        throw exception("Unexpected response from IPFS add: " + response);
    }
    string cid = root["Hash"].asString();

    //mark as pinned in the cache immediately - without this, isPinned(cid) for content we
    //just added ourselves incorrectly returns false(the cache doesn't know about it until the
    //next full pin/ls reload, which may never happen again once loaded), so every caller that
    //checks isPinned first(eg a storage pool costing its own just-published metadata) takes the
    //slow path: queuing a download job behind whatever the async job queue is already working
    //through, which can be tied up for a very long time on unrelated historical content
    if (pinFile) {
        std::lock_guard<std::mutex> lock(_pinnedCacheMutex);
        _pinnedCache.insert(cid);
    }
    return cid;
}

/**
 * Function that determines if a url is pointing to a file on IPFS
 * @param url
 * @return
 */
bool IPFS::isIPFSurl(const string& url) {
    const char* prefix = "ipfs://";
    const size_t prefixLength = 7; // Length of "ipfs://"

    // Check if the input string is at least as long as the prefix
    if (url.length() < prefixLength) {
        return false;
    }

    // Compare the characters case-insensitively
    for (size_t i = 0; i < prefixLength; ++i) {
        if (tolower(url[i]) != prefix[i]) {
            return false;
        }
    }

    //check if remainder is a valid cid
    return isValidCID(url.substr(prefixLength));
}
/**
 * Determines the multiaddr the pool server should use to reach this node.
 * Detects our WAN IP (getIP), queries the local node's /id for its advertised
 * addresses, and filters those to only ones ending in "/p2p/<ourId>" (direct or
 * via a /p2p-circuit relay) so a bootstrap peer's address is never mistaken for
 * ours. Runs the surviving addresses through findPublicAddress. Falls back to
 * the bare peerId if nothing in /id clearly identifies us, or to the unfiltered
 * findPublicAddress result if the local ID could not be parsed.
 */
string IPFS::getPeerId() const {
    //get this machines ip address
    std::string ip = getIP();

    //get list of addresses for the ipfs node
    std::string idString = _command("id");
    auto addresses = extractAddresses(idString);

    // Filter out any address whose trailing "/p2p/<id>" segment does NOT
    // match the local node's own ID. Without this filter, the upstream
    // /id response can contain addresses of peers the local Kubo is
    // connected to (especially on older Kubo versions or when Relay is
    // enabled) and findPublicAddress's priority-3 fabrication path can
    // accidentally return a bootstrap node's multiaddr as "ours".
    // See memory/project_peerid_bootstrap_bug.md for the history.
    std::string localId = extractIdField(idString);
    if (!localId.empty()) {
        const std::string marker = "/p2p/" + localId;
        std::vector<std::string> filtered;
        for (const auto& addr: addresses) {
            // An address is "ours" if it contains /p2p/<localId>, either at
            // the end (direct) or in the middle with a /p2p-circuit/ relay
            // after it (e.g. /ip4/X/tcp/Y/p2p/RELAY/p2p-circuit/p2p/US).
            // Accept both cases — the final /p2p/<localId> must be present.
            // Simplest check: address ENDS in marker, OR contains marker
            // preceded by /p2p-circuit.
            if (addr.size() >= marker.size() &&
                addr.compare(addr.size() - marker.size(), marker.size(), marker) == 0) {
                filtered.push_back(addr);
            }
        }
        if (!filtered.empty()) {
            return findPublicAddress(filtered, ip);
        }
        // Nothing in the /id response clearly identifies us. Fall back to
        // returning just the bare peerId so at least the pool server has
        // a stable identifier for this node.
        return localId;
    }

    //find the one that best represents the public ip address
    return findPublicAddress(addresses, ip);
}

/**
 * Returns the CID from an IPFS url.  Will throw an error if not an IPFS url
 * @param url
 * @return
 */
std::string IPFS::getCID(const string& url) {
    if (!isIPFSurl(url)) throw out_of_range("Not an IPFS url");
    return url.substr(7);
}
bool IPFS::isLostCID(const std::string& cid) {
    return std::binary_search(_knownLostCID.begin(), _knownLostCID.end(), cid);
}

/**
 * A bit of a hacky method of removing known invalid CIDs.
 * Would be nice to have this actually validate cid format but this works for all bad cids i have seen so far
 * @param cid
 * @return
 */
bool IPFS::isValidCID(const string& cid) {
    //check if no cid provided
    if (cid.empty()) return false;

    //check only alphanumeric characters
    return std::all_of(cid.begin(), cid.end(), [](unsigned char c) {
        return std::isalnum(c);
    });
}
