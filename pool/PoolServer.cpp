//
// PoolServer.cpp - the pool server's embedded HTTP server (Boost.Asio).
//
// Listens on the configured port with a small accept-thread + worker-pool
// model, parses raw HTTP by hand (no framework), and serves the DigiAsset
// Permanent Storage Pool protocol endpoints:
//   GET  /permanent/<page>.json  - the canonical asset->CID work list
//   POST /keepalive              - node liveness + payout-address registration
//   POST /list/<floor>.json      - mctrivia-protocol registration/list call
//   GET  /nodes.json, /map.json, /bad.json - node discovery + world map data
//   GET  /pool/stats.json        - public treasury/donation/ledger stats
// Node registrations are persisted via PoolDatabase; the registering node's
// real IP is resolved (X-Forwarded-For behind the reverse proxy) so it can be
// geolocated for the map. The anonymous namespace holds the HTTP/JSON/IP
// parsing helpers and the read-only DigiByte Core + explorer lookups used to
// build the stats response.
//

#include "PoolServer.h"
#include "CoreRpc.h"
#include "PoolDatabase.h"
#include "CurlHandler.h"
#include "WalletLock.h"
#include "KuboClient.h"
#include "PeerIdent.h"
#include "PoolLog.h"
#include "StoragePlan.h"
#include "crypto/SHA256.h"
#include "Version.h"
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <jsoncpp/json/json.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
    // --- Minimal URL decode -------------------------------------------------
    // Form-encoded body parser needs this. %HH -> byte, '+' -> space.
    std::string urlDecode(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); i++) {
            char c = s[i];
            if (c == '+') {
                out += ' ';
            } else if (c == '%' && i + 2 < s.size()) {
                char hi = s[i + 1];
                char lo = s[i + 2];
                auto hex = [](char h) -> int {
                    if (h >= '0' && h <= '9') return h - '0';
                    if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                    if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                    return -1;
                };
                int h = hex(hi);
                int l = hex(lo);
                if (h >= 0 && l >= 0) {
                    out += (char) ((h << 4) | l);
                    i += 2;
                } else {
                    out += c;
                }
            } else {
                out += c;
            }
        }
        return out;
    }

    // --- Form body parser ---------------------------------------------------
    // "a=1&b=2&c=3" -> {"a":"1","b":"2","c":"3"}. Values that appear more
    // than once: last wins (simple, matches expected client behavior).
    std::map<std::string, std::string> parseFormBody(const std::string& body) {
        std::map<std::string, std::string> out;
        size_t pos = 0;
        while (pos < body.size()) {
            size_t amp = body.find('&', pos);
            std::string pair = body.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
            size_t eq = pair.find('=');
            if (eq != std::string::npos) {
                out[urlDecode(pair.substr(0, eq))] = urlDecode(pair.substr(eq + 1));
            } else if (!pair.empty()) {
                out[urlDecode(pair)] = "";
            }
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
        return out;
    }

    // --- Naive JSON field extractor ----------------------------------------
    // The /list endpoint body is a small JSON object with 3-5 known string
    // or numeric fields. We don't need a full JSON parser here — pulling in
    // jsoncpp for the pool exe was pointless for this — so use a targeted
    // regex-free scan. Returns the raw value (unquoted for strings, as-is
    // for numbers), or empty string if not found.
    std::string jsonField(const std::string& body, const std::string& key) {
        std::string needle = "\"" + key + "\"";
        size_t pos = body.find(needle);
        if (pos == std::string::npos) return "";
        pos = body.find(':', pos + needle.size());
        if (pos == std::string::npos) return "";
        pos++;
        while (pos < body.size() && std::isspace((unsigned char) body[pos])) pos++;
        if (pos >= body.size()) return "";

        if (body[pos] == '"') {
            // String value: find closing quote (ignoring escape sequences
            // for our tiny use case — peerIds and payout addresses don't
            // contain quotes or backslashes).
            pos++;
            size_t end = body.find('"', pos);
            if (end == std::string::npos) return "";
            return body.substr(pos, end - pos);
        }
        // Numeric / bool / null: read until separator
        size_t end = pos;
        while (end < body.size() &&
               body[end] != ',' && body[end] != '}' && body[end] != ']' &&
               !std::isspace((unsigned char) body[end])) {
            end++;
        }
        return body.substr(pos, end - pos);
    }

    // --- DigiByte Core JSON-RPC (read-only, for the stats page) ------------
    // Returns the numeric "result" of an RPC call, or a negative sentinel on
    // any failure so callers can tell "0 balance" from "couldn't reach core".
    double rpcNumber(const std::string& rpcUser, const std::string& rpcPass,
                     int rpcPort, const std::string& method,
                     const std::string& paramsJson) {
        if (rpcUser.empty()) return -1.0;
        std::string body = "{\"jsonrpc\":\"1.0\",\"id\":\"poolstats\",\"method\":\"" +
                           method + "\",\"params\":" + paramsJson + "}";
        std::string url = CoreRpc::url(rpcUser, rpcPass, rpcPort);
        std::string resp;
        long status = 0;
        try {
            status = CurlHandler::postJson(url, body, resp, 8000);
        } catch (...) {
            return -1.0;
        }
        if (status < 200 || status >= 300) return -1.0;
        std::string val = jsonField(resp, "result");
        if (val.empty() || val == "null") return -1.0;
        try {
            return std::stod(val);
        } catch (...) {
            return -1.0;
        }
    }

    // Wallet balance actually SPENDABLE for payouts: the listunspent sum
    // (unlocked, spendable, confirmed outputs), NOT getbalance. getbalance counts
    // DGB in outputs coin selection can't use - notably UTXOs the DigiAsset node
    // lockunspent-locks to protect asset/treasury coins - so it overstates what
    // payouts can draw. This mirrors PoolDashboard::getWalletBalance so the public
    // /stats "available" figure matches the real, spendable payout budget instead
    // of a number the pool can't actually pay out. -1.0 on RPC error.
    double rpcSpendableBalance(const std::string& rpcUser, const std::string& rpcPass, int rpcPort) {
        if (rpcUser.empty()) return -1.0;
        std::string body = "{\"jsonrpc\":\"1.0\",\"id\":\"poolstats\",\"method\":\"listunspent\",\"params\":[1,9999999]}";
        std::string url = CoreRpc::url(rpcUser, rpcPass, rpcPort);
        std::string resp;
        long status = 0;
        try { status = CurlHandler::postJson(url, body, resp, 8000); }
        catch (...) { return -1.0; }
        if (status < 200 || status >= 300) return -1.0;
        size_t rpos = resp.find("\"result\"");
        if (rpos == std::string::npos) return -1.0;
        // "result":null means the RPC failed - not an empty wallet.
        size_t rcolon = resp.find(':', rpos + 8);
        if (rcolon != std::string::npos) {
            size_t rv = resp.find_first_not_of(" \t", rcolon + 1);
            if (rv != std::string::npos && resp.compare(rv, 4, "null") == 0) return -1.0;
        }
        double total = 0.0;
        const std::string key = "\"amount\"";
        size_t pos = rpos;
        while ((pos = resp.find(key, pos)) != std::string::npos) {
            size_t colon = resp.find(':', pos + key.size());
            if (colon == std::string::npos) break;
            size_t s = resp.find_first_not_of(" \t", colon + 1);
            if (s == std::string::npos) break;
            try { total += std::stod(resp.substr(s)); } catch (...) {}
            pos = colon + 1;
        }
        return total;
    }

    // Fetch an address's on-chain totals from an Esplora-style explorer API
    // (GET <prefix><address>, as digiexplorer.info serves at /api/address/).
    // Fills receivedDgb (all funded) and balanceDgb (funded - spent) from
    // chain_stats. Returns false on any failure. Used because the treasury
    // address lives in an external wallet the pool node can't query via RPC.
    bool esploraAddress(const std::string& apiPrefix, const std::string& address,
                        double& receivedDgb, double& balanceDgb) {
        if (apiPrefix.empty() || address.empty()) return false;
        std::string body;
        try {
            body = CurlHandler::get(apiPrefix + address, 8000);
        } catch (...) {
            return false;
        }
        // Scope parsing to chain_stats so we don't accidentally read the
        // mempool_stats block, which repeats the same field names.
        size_t cs = body.find("\"chain_stats\"");
        if (cs == std::string::npos) return false;
        std::string chain = body.substr(cs);
        std::string fundedStr = jsonField(chain, "funded_txo_sum");
        if (fundedStr.empty()) return false;
        std::string spentStr = jsonField(chain, "spent_txo_sum");
        try {
            double funded = std::stod(fundedStr);
            double spent = spentStr.empty() ? 0.0 : std::stod(spentStr);
            receivedDgb = funded / 100000000.0;
            balanceDgb = (funded - spent) / 100000000.0;
            return true;
        } catch (...) {
            return false;
        }
    }

    // Minimal JSON string escaper for building the stats response by hand.
    std::string jsonEscape(const std::string& s) {
        std::string out;
        out.reserve(s.size() + 8);
        for (char c: s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n";  break;
                case '\r': out += "\\r";  break;
                case '\t': out += "\\t";  break;
                // Escape <, >, & as \uXXXX too: still valid JSON (a parser decodes
                // them back to the same char) but a raw HTML sink on the landing
                // page can never see a literal "<script>". Defense-in-depth for the
                // untrusted peer/discovered-pool strings we splice into stats.json.
                case '<':  out += "\\u003c"; break;
                case '>':  out += "\\u003e"; break;
                case '&':  out += "\\u0026"; break;
                default:
                    if ((unsigned char) c < 0x20) {
                        char b[8];
                        snprintf(b, sizeof(b), "\\u%04x", (unsigned char) c);
                        out += b;
                    } else {
                        out += c;
                    }
            }
        }
        return out;
    }

    // Case-insensitive lookup of a single HTTP header's value from the raw
    // header block (everything before the blank line). Returns "" if absent.
    std::string getHeaderValue(const std::string& headers, const std::string& name) {
        std::string lc;
        lc.reserve(headers.size());
        for (char c : headers) lc += (char) std::tolower((unsigned char) c);
        std::string key = name;
        for (char& c : key) c = (char) std::tolower((unsigned char) c);
        // Header lines are always preceded by a CRLF (the request line is
        // first), so match "\r\n<key>:". lc and headers share offsets since
        // lowercasing doesn't change length.
        size_t p = lc.find("\r\n" + key + ":");
        if (p == std::string::npos) return "";
        size_t valStart = p + 2 + key.size() + 1;
        size_t valEnd = headers.find("\r\n", valStart);
        std::string val = headers.substr(valStart,
            valEnd == std::string::npos ? std::string::npos : valEnd - valStart);
        size_t a = val.find_first_not_of(" \t");
        size_t b = val.find_last_not_of(" \t");
        if (a == std::string::npos) return "";
        return val.substr(a, b - a + 1);
    }

    // Is this a routable public IP? We only plot public addresses on the map,
    // so a loopback/LAN address (a test node on the same host, or a proxy hop
    // leaking through) never geolocates to a bogus pin.
    bool isPublicIp(const std::string& ip) {
        if (ip.empty()) return false;
        if (ip == "::1" || ip == "0.0.0.0") return false;
        if (ip.rfind("127.", 0) == 0) return false;      // loopback
        if (ip.rfind("10.", 0) == 0) return false;       // RFC1918
        if (ip.rfind("192.168.", 0) == 0) return false;  // RFC1918
        if (ip.rfind("169.254.", 0) == 0) return false;  // link-local
        if (ip.rfind("172.", 0) == 0) {                  // 172.16-31.x = RFC1918
            size_t dot = ip.find('.', 4);
            if (dot != std::string::npos) {
                try {
                    int second = std::stoi(ip.substr(4, dot - 4));
                    if (second >= 16 && second <= 31) return false;
                } catch (...) {}
            }
        }
        // IPv6 unique-local (fc00::/7) and link-local (fe80::/10).
        std::string lc;
        for (char c : ip) lc += (char) std::tolower((unsigned char) c);
        if (lc.rfind("fc", 0) == 0 || lc.rfind("fd", 0) == 0) return false;
        if (lc.rfind("fe80", 0) == 0) return false;
        return true;
    }

    // The pool server's own public IP, looked up once (via ip-api) and cached.
    // A node that registers from loopback/LAN - e.g. one running ON the pool box,
    // which the setup guide recommends - has no public client IP and would be
    // invisible on the map. We plot it at the pool's own location instead.
    std::string serverPublicIp() {
        static std::mutex m;
        static std::string cached;
        static bool tried = false;
        std::lock_guard<std::mutex> lk(m);
        if (tried) return cached;
        tried = true;
        try {
            std::string ip = CurlHandler::get("http://ip-api.com/line/?fields=query", 8000);
            size_t a = ip.find_first_not_of(" \t\r\n");
            size_t b = ip.find_last_not_of(" \t\r\n");
            if (a != std::string::npos) ip = ip.substr(a, b - a + 1); else ip.clear();
            if (isPublicIp(ip)) cached = ip;
        } catch (...) {}
        return cached;
    }

    // Work out the registering node's real IP. Behind the Caddy reverse proxy
    // every connection arrives from 127.0.0.1, so the true client address is in
    // X-Forwarded-For (Caddy sets it) or X-Real-IP; fall back to the socket peer
    // for direct connections. If none is a public IP (a co-located/LAN node),
    // fall back to the pool server's own public IP so it still maps.
    std::string resolveClientIp(const std::string& headers, const std::string& socketPeer) {
        std::string xff = getHeaderValue(headers, "X-Forwarded-For");
        if (!xff.empty()) {
            // "client, proxy1, proxy2" — the left-most entry is the origin.
            std::string first = xff.substr(0, xff.find(','));
            size_t a = first.find_first_not_of(" \t");
            size_t b = first.find_last_not_of(" \t");
            if (a != std::string::npos) first = first.substr(a, b - a + 1);
            if (isPublicIp(first)) return first;
        }
        std::string xrip = getHeaderValue(headers, "X-Real-IP");
        if (isPublicIp(xrip)) return xrip;
        if (isPublicIp(socketPeer)) return socketPeer;
        return serverPublicIp();
    }

    // Geolocate a batch of IPs via ip-api.com (free, no key, server-side only).
    // Returns IP -> JSON fragment ("lat":..,"lon":..,"city":..,"country":..).
    std::map<std::string, std::string> geolocateBatch(const std::vector<std::string>& ips) {
        std::map<std::string, std::string> out;
        if (ips.empty()) return out;
        std::string body = "[";
        for (size_t i = 0; i < ips.size(); i++) {
            if (i) body += ",";
            body += "{\"query\":\"" + ips[i] + "\"}";
        }
        body += "]";
        std::string resp;
        long status = 0;
        try {
            status = CurlHandler::postJson(
                "http://ip-api.com/batch?fields=status,lat,lon,city,country,query",
                body, resp, 12000);
        } catch (...) { return out; }
        if (status < 200 || status >= 300) return out;

        // ip-api returns a flat array of objects; walk them one {..} at a time.
        size_t pos = 0;
        while (true) {
            size_t ob = resp.find('{', pos);
            if (ob == std::string::npos) break;
            size_t cb = resp.find('}', ob);
            if (cb == std::string::npos) break;
            std::string obj = resp.substr(ob, cb - ob + 1);
            pos = cb + 1;
            if (jsonField(obj, "status") != "success") continue;
            std::string q = jsonField(obj, "query");
            std::string lat = jsonField(obj, "lat");
            std::string lon = jsonField(obj, "lon");
            if (q.empty() || lat.empty() || lon.empty()) continue;
            out[q] = "\"lat\":" + lat + ",\"lon\":" + lon +
                     ",\"city\":\"" + jsonEscape(jsonField(obj, "city")) + "\"," +
                     "\"country\":\"" + jsonEscape(jsonField(obj, "country")) + "\"";
        }
        return out;
    }

    // --- HTTP response builder ---------------------------------------------
    // Assemble a complete HTTP/1.1 response (status line, content-type/length,
    // permissive CORS, Connection: close) with the given body.
    std::string buildResponse(int status,
                              const std::string& contentType,
                              const std::string& body) {
        const char* reason;
        switch (status) {
            case 200: reason = "OK"; break;
            case 201: reason = "Created"; break;
            case 202: reason = "Accepted"; break;
            case 204: reason = "No Content"; break;
            case 400: reason = "Bad Request"; break;
            case 401: reason = "Unauthorized"; break;
            case 403: reason = "Forbidden"; break;
            case 404: reason = "Not Found"; break;
            case 405: reason = "Method Not Allowed"; break;
            case 409: reason = "Conflict"; break;
            case 413: reason = "Payload Too Large"; break;
            case 429: reason = "Too Many Requests"; break;
            case 500: reason = "Internal Server Error"; break;
            case 502: reason = "Bad Gateway"; break;
            case 503: reason = "Service Unavailable"; break;
            default:
                reason = status < 300 ? "OK" : status < 400 ? "Redirect" : status < 500 ? "Client Error" : "Server Error";
                break;
        }
        std::ostringstream out;
        out << "HTTP/1.1 " << status << " " << reason << "\r\n"
            << "Content-Type: " << contentType << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Access-Control-Allow-Origin: *\r\n"
            << "Connection: close\r\n"
            << "\r\n"
            << body;
        return out.str();
    }
}

// Open, bind, and listen on the given TCP port immediately (so a bind failure
// surfaces at construction), but don't accept connections until start(). The
// io_context work guard is held as a member so the worker pool doesn't drain
// as soon as the constructor returns.
PoolServer::PoolServer(PoolDatabase& db, unsigned int port)
    : _db(db),
      _port(port),
      _io(),
      _workGuard(boost::asio::make_work_guard(_io)),
      _acceptor(_io) {
    // _workGuard as a MEMBER, not a local — same fix as RPC::Server in
    // the main exe. Without this the thread pool exits right after the
    // ctor returns.
    // Bind LOOPBACK only. All legitimate traffic arrives via localhost - the
    // Caddy reverse proxy (public HTTPS) and any co-located node both connect to
    // 127.0.0.1:<port>. Binding 0.0.0.0 needlessly exposed the pool directly to
    // the internet. (audit MUST-FIX #6/#7)
    boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::make_address("127.0.0.1"), (unsigned short) _port);
    _acceptor.open(endpoint.protocol());
    _acceptor.set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
    _acceptor.bind(endpoint);
    _acceptor.listen();
}

PoolServer::~PoolServer() {
    stop();
}

// Spin up the worker thread pool (running the io_context) and the dedicated
// accept thread. Idempotent — a second call while running is a no-op.
void PoolServer::start() {
    if (_running.exchange(true)) return;

    // Thread pool for request handling.
    const size_t poolSize = 8;
    for (size_t i = 0; i < poolSize; i++) {
        _threadPool.emplace_back([this]() {
            try { _io.run(); }
            catch (...) {}
        });
    }

    // Dedicated accept thread. Same pattern as RPC::Server.
    _acceptThread = std::thread([this]() { this->acceptLoop(); });

    // Peer-sync thread (only if peers are configured).
    if (!_peers.empty()) {
        _peerRunning.store(true);
        _peerThread = std::thread([this]() { this->peerSyncLoop(); });
    }

    // Discovery thread (only if a seed or our own public URL is set).
    if (!_seed.empty() || !_publicUrl.empty()) {
        _discoveryRunning.store(true);
        _discoveryThread = std::thread([this]() { this->discoveryLoop(); });
    }
}

// Stop accepting, release the work guard, stop the io_context, and join the
// accept thread and every worker. Idempotent; also called from the destructor.
void PoolServer::stop() {
    if (!_running.exchange(false)) return;

    // Close the acceptor first so the accept loop's blocking accept()
    // returns with an error and the thread exits cleanly.
    boost::system::error_code ec;
    _acceptor.close(ec);

    _workGuard.reset();
    _io.stop();

    _peerRunning.store(false);
    if (_peerThread.joinable()) _peerThread.join();
    _discoveryRunning.store(false);
    if (_discoveryThread.joinable()) _discoveryThread.join();

    if (_acceptThread.joinable()) _acceptThread.join();
    for (auto& t: _threadPool) {
        if (t.joinable()) t.join();
    }
    _threadPool.clear();
}

// Accept-thread body: block on accept(), bump the request counter, and post
// each accepted socket to the io_context worker pool for handling. Exits when
// stop() closes the acceptor.
void PoolServer::acceptLoop() {
    while (_running.load()) {
        boost::system::error_code ec;
        boost::asio::ip::tcp::socket socket(_io);
        _acceptor.accept(socket, ec);
        if (ec) {
            // Happens on stop() when the acceptor is closed. Exit the loop.
            if (!_running.load()) break;
            continue;
        }
        uint64_t id = ++_requestCount;
        boost::asio::post(_io, [this, s = std::move(socket), id]() mutable {
            this->handleConnection(std::move(s), id);
        });
    }
}

// Worker-thread body for one connection: read the HTTP headers (up to a 16 KB
// cap) then the Content-Length body, parse the request line into method/path,
// resolve the client's real IP for geolocation, dispatch through
// handleRequest, and write the response. Best-effort — any error just drops
// the connection. Always shuts down and closes the socket at the end.
void PoolServer::handleConnection(boost::asio::ip::tcp::socket socket, uint64_t /*id*/) {
    try {
        // Hard read/write deadline so a slow client (slowloris / RUDY) can't park
        // a worker thread forever - without this, 8 trickle connections take the
        // whole pool offline. (audit MUST-FIX #6)
        // SO_RCVTIMEO bounds ONE read, so a client sending a byte every few
        // seconds still held the worker for minutes; the whole request must
        // also arrive within REQUEST_DEADLINE.
        {
            int timeoutMs = 5000;   // 5s per read; Windows SO_RCVTIMEO optval is ms
            setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, (const char*) &timeoutMs, sizeof(timeoutMs));
            setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, (const char*) &timeoutMs, sizeof(timeoutMs));
        }
        const auto REQUEST_DEADLINE = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        auto pastDeadline = [&]() { return std::chrono::steady_clock::now() > REQUEST_DEADLINE; };
        // Read request headers. HTTP headers are terminated by \r\n\r\n.
        // We read in chunks until we see the terminator or exceed a sanity
        // cap. For the pool server's tiny requests, 16 KB is plenty.
        const size_t MAX_HEADER = 16 * 1024;
        std::string buf;
        buf.reserve(1024);
        char chunk[1024];
        size_t bodyStart = std::string::npos;

        while (buf.size() < MAX_HEADER && !pastDeadline()) {
            boost::system::error_code ec;
            size_t n = socket.read_some(boost::asio::buffer(chunk, sizeof(chunk)), ec);
            if (ec || n == 0) break;
            buf.append(chunk, n);
            size_t found = buf.find("\r\n\r\n");
            if (found != std::string::npos) {
                bodyStart = found + 4;
                break;
            }
        }
        if (bodyStart == std::string::npos) {
            // Malformed or empty request — drop.
            return;
        }

        std::string headers = buf.substr(0, bodyStart - 4);

        // Parse request line: "METHOD /path HTTP/1.1\r\n"
        size_t eol = headers.find("\r\n");
        std::string requestLine = (eol == std::string::npos)
                                          ? headers
                                          : headers.substr(0, eol);
        size_t sp1 = requestLine.find(' ');
        size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : requestLine.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) return;
        std::string method = requestLine.substr(0, sp1);
        std::string path = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);

        // Pull Content-Length so we know how much body to wait for.
        size_t contentLength = 0;
        {
            std::string lc;
            lc.reserve(headers.size());
            for (char c: headers) lc += (char) std::tolower((unsigned char) c);
            size_t clPos = lc.find("content-length:");
            if (clPos != std::string::npos) {
                clPos += strlen("content-length:");
                while (clPos < lc.size() && std::isspace((unsigned char) lc[clPos])) clPos++;
                // The header block is cut before its final "\r\n", so the last header
                // ends at the end of the string rather than at a "\r\n".
                size_t clEnd = lc.find("\r\n", clPos);
                if (clEnd == std::string::npos) clEnd = lc.size();
                try {
                    contentLength = (size_t) std::stoul(lc.substr(clPos, clEnd - clPos));
                } catch (...) {}
            }
        }

        // Cap the body size up front: the pool's requests are tiny, so refuse an
        // oversized Content-Length - an unauthenticated multi-GB body would drive
        // the worker pool to OOM. (audit MUST-FIX #5)
        const size_t MAX_BODY = 64 * 1024;
        if (contentLength > MAX_BODY) {
            boost::system::error_code wec;
            std::string tooBig = "HTTP/1.1 413 Payload Too Large\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            boost::asio::write(socket, boost::asio::buffer(tooBig), wec);
            return;
        }

        // Read the body (part already in buf + any remainder from the socket).
        std::string body = buf.substr(bodyStart);
        while (body.size() < contentLength) {
            if (pastDeadline()) return;
            boost::system::error_code ec;
            size_t n = socket.read_some(boost::asio::buffer(chunk, sizeof(chunk)), ec);
            if (ec || n == 0) break;
            body.append(chunk, n);
        }
        if (body.size() < contentLength) return;   // client gave up or timed out mid-body
        if (body.size() > contentLength) body.resize(contentLength);

        // Resolve the registering node's real IP (X-Forwarded-For behind the
        // proxy, else the socket peer) for the world-map geolocation.
        std::string socketPeer;
        {
            boost::system::error_code pec;
            auto rep = socket.remote_endpoint(pec);
            if (!pec) socketPeer = rep.address().to_string();
        }
        std::string clientIp = resolveClientIp(headers, socketPeer);
        // From the pool box itself, not relayed by Caddy (which always adds
        // X-Forwarded-For): the pool box's own node on its loopback psp URL.
        bool localRequest = (socketPeer.rfind("127.", 0) == 0 || socketPeer == "::1") &&
                            getHeaderValue(headers, "X-Forwarded-For").empty() &&
                            getHeaderValue(headers, "X-Real-IP").empty() &&
                            getHeaderValue(headers, "Forwarded").empty();

        // Dispatch.
        int status = 200;
        std::string contentType = "application/json; charset=utf-8";
        std::string responseBody;
        handleRequest(method, path, body, clientIp, localRequest, status, contentType, responseBody);

        std::string raw = buildResponse(status, contentType, responseBody);
        boost::asio::write(socket, boost::asio::buffer(raw));
    } catch (...) {
        // Best-effort. Drop the connection on any error.
    }
    boost::system::error_code ignored;
    socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored);
    socket.close(ignored);
}

// Route a parsed request (method + path) to the matching endpoint handler,
// writing the status, content-type, and body into the out-params. Unmatched
// requests get a 404 JSON error. clientIp is threaded through to the handlers
// that register nodes.
void PoolServer::handleRequest(const std::string& method,
                               const std::string& path,
                               const std::string& body,
                               const std::string& clientIp,
                               bool localRequest,
                               int& outStatus,
                               std::string& outContentType,
                               std::string& outBody) {
    outStatus = 200;
    outContentType = "application/json; charset=utf-8";

    // --- GET /permanent/<page>.json ----------------------------------------
    if (method == "GET" && path.rfind("/permanent/", 0) == 0) {
        handlePermanent(path, outStatus, outBody);
        return;
    }

    // --- POST /keepalive ---------------------------------------------------
    if (method == "POST" && path == "/keepalive") {
        handleKeepalive(body, clientIp, localRequest, outBody);
        return;
    }

    // --- POST /list/<floor>.json -------------------------------------------
    if (method == "POST" && path.rfind("/list/", 0) == 0) {
        handleList(path, body, clientIp, localRequest, outStatus, outBody);
        return;
    }

    // --- POST /identity (a node proving it holds its IPFS key) ------------
    if (method == "POST" && path == "/identity") {
        handleIdentity(body, clientIp, localRequest, outStatus, outBody);
        return;
    }

    // --- POST /proof (a node's answer to its storage challenge) -----------
    if (method == "POST" && path == "/proof") {
        handleProof(body, outStatus, outBody);
        return;
    }

    // --- POST /permanent/add (token-gated marketplace/operator ingestion) --
    if (method == "POST" && path == "/permanent/add") {
        handlePermanentAdd(body, outStatus, outBody);
        return;
    }

    // --- POST /permanent/remove (token-gated, the inverse of add) ----------
    if (method == "POST" && path == "/permanent/remove") {
        handlePermanentRemove(body, outStatus, outBody);
        return;
    }

    // --- GET /nodes.json ---------------------------------------------------
    if (method == "GET" && path == "/nodes.json") {
        handleNodes(outBody);
        return;
    }

    // --- GET /map.json -----------------------------------------------------
    if (method == "GET" && path == "/map.json") {
        handleMap(outBody);
        return;
    }

    // --- GET /bad.json -----------------------------------------------------
    if (method == "GET" && path == "/bad.json") {
        handleBad(outBody);
        return;
    }

    // --- GET /pool/stats.json ----------------------------------------------
    // Public donation/treasury stats for the pool web page.
    if (method == "GET" && path == "/pool/stats.json") {
        handleStats(outBody);
        return;
    }

    // Peer-pool API (independent pools that are aware of each other). Routed by
    // prefix because the token rides in the ?token= query. Token-gated.
    if (method == "GET" && path.rfind("/peer/status", 0) == 0) {
        handlePeerStatus(path, outStatus, outBody);
        return;
    }
    if (method == "GET" && path.rfind("/peer/ledger", 0) == 0) {
        handlePeerLedger(path, outStatus, outBody);
        return;
    }
    if (method == "GET" && path.rfind("/peer/assets", 0) == 0) {
        handlePeerAssets(path, outStatus, outBody);
        return;
    }
    // Open discovery (display-only directory) - no token.
    if (method == "GET" && path.rfind("/peer/list", 0) == 0) {
        handlePeerList(path, outStatus, outBody);
        return;
    }
    if (method == "POST" && path == "/peer/announce") {
        handlePeerAnnounce(body, outStatus, outBody);
        return;
    }
    if (method == "POST" && path.rfind("/peer/testannounce", 0) == 0) {
        handlePeerTestAnnounce(path, outStatus, outBody);
        return;
    }

    // --- Fallback ----------------------------------------------------------
    outStatus = 404;
    outBody = "{\"error\":\"not found\"}";
}

// Store the wallet/treasury config used to build /pool/stats.json (donation
// address, local Core RPC creds, explorer tx-link prefix and address API
// prefix) and invalidate the stats cache so the next request refreshes.
void PoolServer::setWalletInfo(const std::string& donationAddress,
                               const std::string& rpcUser,
                               const std::string& rpcPass,
                               int rpcPort,
                               const std::string& explorerTxPrefix,
                               const std::string& addrApiPrefix) {
    std::lock_guard<std::mutex> lk(_statsMutex);
    _donationAddress = donationAddress;
    _rpcUser = rpcUser;
    _rpcPass = rpcPass;
    _rpcPort = rpcPort;
    _explorerTxPrefix = explorerTxPrefix;
    _addrApiPrefix = addrApiPrefix;
    _statsCacheTime = 0; // force a refresh on next stats request
}

// Build the public /pool/stats.json body: pool wallet balance, treasury
// received/balance (via explorer), amount paid to hosts, verified/total node
// counts, the geolocated node array for the world map, and the recent-payouts
// ledger. The external lookups (Core RPC, explorer, ip-api geolocation) are
// cached and refreshed at most once every 30s so this endpoint can't be used
// to hammer those services.
void PoolServer::handleStats(std::string& outBody) {
    // Snapshot the wallet config + refresh the cached balances if stale. The
    // RPC calls are rate-limited to once per 30s so this public endpoint can't
    // be used to hammer DigiByte Core.
    std::string donationAddress, explorerPrefix, nodesJson;
    double available = 0.0, received = 0.0, treasuryBalance = 0.0;

    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();

    // 1. Fast snapshot of the config + whether a refresh is due. No I/O here.
    std::string rpcUser, rpcPass, donationAddr, addrApiPrefix;
    int rpcPort;
    bool refreshDue;
    {
        std::lock_guard<std::mutex> lk(_statsMutex);
        refreshDue = (now - _statsCacheTime > 30);
        rpcUser = _rpcUser; rpcPass = _rpcPass; rpcPort = _rpcPort;
        donationAddr = _donationAddress; addrApiPrefix = _addrApiPrefix;
    }

    // 2. Refresh the external data — but ONLY if a refresh is due AND no other
    //    thread is already doing it (try_lock). The blocking Core RPC / explorer
    //    / ip-api calls run with _statsMutex RELEASED, so a flood of stats
    //    requests can't pin the worker pool: losers of the try_lock fall through
    //    and serve the last-known-good cache below. (audit M3)
    if (refreshDue && _statsRefreshMutex.try_lock()) {
        std::lock_guard<std::mutex> refreshGuard(_statsRefreshMutex, std::adopt_lock);

        // Local pool wallet balance actually spendable for payouts (listunspent
        // sum, not getbalance) so the public "available" figure matches what the
        // pool can really pay out rather than an inflated locked-coins total.
        double newAvail = 0.0; bool haveAvail = false;
        if (!rpcUser.empty()) {
            double bal = rpcSpendableBalance(rpcUser, rpcPass, rpcPort);
            if (bal >= 0) { newAvail = bal; haveAvail = true; }
        }
        // Treasury received + balance from a public explorer (external wallet).
        double rec = 0.0, tbal = 0.0; bool haveTreasury = false;
        if (!donationAddr.empty() && !addrApiPrefix.empty()) {
            if (esploraAddress(addrApiPrefix, donationAddr, rec, tbal)) haveTreasury = true;
        }
        // Node geolocation for the world map. Read the active IPs + which ones
        // are uncached (under the lock), geolocate the uncached set (no lock),
        // then merge + rebuild the array (under the lock).
        int64_t weekAgo = now - 7 * 24 * 3600;
        auto ipList = _db.getActiveNodeIps(weekAgo);
        std::vector<std::string> ips, uncached;
        {
            std::lock_guard<std::mutex> lk(_statsMutex);
            for (const auto& ip : ipList) {
                if (ip.empty()) continue;
                ips.push_back(ip);
                if (!_geoCache.count(ip) &&
                    std::find(uncached.begin(), uncached.end(), ip) == uncached.end()) {
                    uncached.push_back(ip);
                }
            }
        }
        std::map<std::string, std::string> freshGeo;
        if (!uncached.empty()) freshGeo = geolocateBatch(uncached); // network, no lock

        // Store all results under the data lock.
        {
            std::lock_guard<std::mutex> lk(_statsMutex);
            if (haveAvail) _cachedAvailable = newAvail;
            if (haveTreasury) { _cachedReceived = rec; _cachedTreasuryBalance = tbal; }
            // Rebuild the geo cache keeping ONLY IPs still in the active set, so it
            // cannot grow without bound as node IPs churn over long uptime. Prefer a
            // fresh geolocation this cycle, else carry the previously-cached value.
            std::map<std::string, std::string> nextGeo;
            for (const auto& ip : ips) {
                auto fresh = freshGeo.find(ip);
                if (fresh != freshGeo.end()) { nextGeo[ip] = fresh->second; continue; }
                auto prev = _geoCache.find(ip);
                if (prev != _geoCache.end()) nextGeo[ip] = prev->second;
            }
            _geoCache.swap(nextGeo);
            std::string arr = "[";
            bool firstNode = true;
            for (const auto& ip : ips) {
                auto it = _geoCache.find(ip);
                if (it == _geoCache.end()) continue;
                if (!firstNode) arr += ",";
                firstNode = false;
                arr += "{" + it->second + "}";
            }
            arr += "]";
            _cachedNodesJson = arr;
            _statsCacheTime = now;
        }
    }

    // 3. Serve the cache (fresh or last-known-good). Fast, no I/O.
    {
        std::lock_guard<std::mutex> lk(_statsMutex);
        donationAddress = _donationAddress;
        explorerPrefix = _explorerTxPrefix;
        available = _cachedAvailable;
        received = _cachedReceived;
        treasuryBalance = _cachedTreasuryBalance;
        nodesJson = _cachedNodesJson;
    }

    double paidToHosts = _db.getPaidTotalDgb();
    unsigned int paidCount = _db.getPaidCount();
    int64_t hourAgo = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count() - 3600;
    unsigned int verifiedNodes = _db.countVerifiedSince(hourAgo);
    unsigned int activeNodes = _db.countActiveNodes();   // 7-day, not failed-out (matches the map/nodes)
    unsigned int totalNodes = _db.countTotalNodes();
    auto recent = _db.getRecentPayouts(15);

    // Peer pools: merge their cached nodes into the map array and build a
    // "network" summary (this pool + every peer). Peer data is best-effort - a
    // down peer just contributes up:false and its last-known numbers.
    std::string peersJson = "[";
    std::string directoryJson = "[";
    std::string networkNodes = nodesJson;   // start with our own nodes[]
    unsigned int netActive = activeNodes;
    double netTreasury = treasuryBalance, netPaid = paidToHosts;
    size_t netPools = 1;
    size_t dirCount = 0;
    {
        std::lock_guard<std::mutex> lk(_peerMutex);
        netPools = 1 + _peerStates.size();
        bool firstPeer = true;
        for (const auto& kv : _peerStates) {
            const PeerState& p = kv.second;
            if (!firstPeer) peersJson += ",";
            firstPeer = false;
            peersJson += "{\"url\":\"" + jsonEscape(p.url) + "\",\"up\":" + (p.up ? "true" : "false") +
                         ",\"nodesActive\":" + std::to_string(p.nodesActive) +
                         ",\"treasuryBalance\":" + std::to_string(p.treasuryBalance) +
                         ",\"paidTotal\":" + std::to_string(p.paidTotal) +
                         ",\"version\":\"" + jsonEscape(p.version) + "\"}";
            netActive += p.nodesActive;
            netTreasury += p.treasuryBalance;
            netPaid += p.paidTotal;
            // Merge this peer's node array (tagged) into the map.
            auto nj = _peerNodesJson.find(kv.first);
            if (nj != _peerNodesJson.end() && nj->second.size() > 2) {
                std::string inner = nj->second.substr(1, nj->second.size() - 2); // strip [ ]
                if (!inner.empty()) {
                    if (networkNodes.size() > 2) networkNodes.insert(networkNodes.size() - 1, "," + inner);
                    else networkNodes = "[" + inner + "]";
                }
            }
        }
        // Discovered (untrusted) pools - DISPLAY ONLY. Listed separately and shown
        // on the map; never mirrored or used for payout-dedup.
        bool firstDir = true;
        for (const auto& kv: _directory) {
            const DiscoveredPool& d = kv.second;
            if (_peerStates.count(d.url)) continue;   // already an explicit trusted peer
            if (!firstDir) directoryJson += ",";
            firstDir = false;
            directoryJson += "{\"url\":\"" + jsonEscape(d.url) + "\",\"up\":" + (d.up ? "true" : "false") +
                             ",\"nodesActive\":" + std::to_string(d.nodesActive) +
                             ",\"treasuryBalance\":" + std::to_string(d.treasuryBalance) + "}";
            dirCount++;
            auto nj = _directoryNodesJson.find(kv.first);
            if (nj != _directoryNodesJson.end() && nj->second.size() > 2) {
                std::string inner = nj->second.substr(1, nj->second.size() - 2);
                if (!inner.empty()) {
                    if (networkNodes.size() > 2) networkNodes.insert(networkNodes.size() - 1, "," + inner);
                    else networkNodes = "[" + inner + "]";
                }
            }
        }
    }
    peersJson += "]";
    directoryJson += "]";

    std::ostringstream js;
    js.setf(std::ios::fixed);
    js.precision(8);
    js << "{"
       // Build this pool server is running. Nothing else exposes it: after a deploy
       // there was no way to confirm from outside the box that the new binary had
       // actually taken, and a peer pool running a stale build was invisible until
       // it misbehaved. Bare version ("0.3.3-win.131"), not the product string, so
       // consumers can compare it without parsing a prefix.
       << "\"version\":\"" << jsonEscape(getVersionString()) << "\","
       << "\"donationAddress\":\"" << jsonEscape(donationAddress) << "\","
       << "\"payoutsEnabled\":" << (_payoutsEnabled.load() ? "true" : "false") << ","
       << "\"receivedTotal\":" << received << ","
       << "\"treasuryBalance\":" << treasuryBalance << ","
       << "\"available\":" << available << ","
       << "\"paidToHosts\":" << paidToHosts << ","
       << "\"payoutCount\":" << paidCount << ","
       << "\"verifiedNodes\":" << verifiedNodes << ","
       << "\"activeNodes\":" << activeNodes << ","
       << "\"totalNodes\":" << totalNodes << ","
       << "\"nodes\":" << networkNodes << ","
       << "\"network\":{\"pools\":" << netPools
       << ",\"totalPools\":" << (netPools + dirCount)
       << ",\"nodesActive\":" << netActive
       << ",\"treasuryBalance\":" << netTreasury
       << ",\"paidTotal\":" << netPaid
       << ",\"peers\":" << peersJson
       << ",\"directory\":" << directoryJson << "},"
       << "\"explorerTxPrefix\":\"" << jsonEscape(explorerPrefix) << "\","
       << "\"recentPayouts\":[";
    for (size_t i = 0; i < recent.size(); i++) {
        const auto& r = recent[i];
        if (i) js << ",";
        js << "{\"address\":\"" << jsonEscape(r.payoutAddress) << "\","
           << "\"amount\":" << (r.amountDgbSat / 100000000.0) << ","
           << "\"paidAt\":" << r.paidAt << ","
           << "\"txid\":\"" << jsonEscape(r.txid) << "\"}";
    }
    js << "]}";
    outBody = js.str();
}

// ===========================================================================
//  Peer pools - independent pools that are AWARE of each other. Each pool stays
//  self-contained (own wallet, own payouts) but exposes a token-gated /peer/*
//  API and runs a background sync that learns its peers' liveness + stats,
//  mirrors their permanent list, and caches their nodes for a merged world map.
// ===========================================================================
namespace {
    // Read a query-string param ("...?token=abc&x=1" -> "abc").
    std::string queryParam(const std::string& pathWithQuery, const std::string& key) {
        size_t q = pathWithQuery.find('?');
        if (q == std::string::npos) return "";
        std::string qs = pathWithQuery.substr(q + 1);
        std::string needle = key + "=";
        size_t p = 0;
        while (p <= qs.size()) {
            size_t amp = qs.find('&', p);
            std::string pair = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
            if (pair.rfind(needle, 0) == 0) return pair.substr(needle.size());
            if (amp == std::string::npos) break;
            p = amp + 1;
        }
        return "";
    }
    // Minimal scalar/array extractors for OUR OWN peer wire format (small, trusted).
    double peerJsonNum(const std::string& s, const std::string& key, double fallback = 0.0) {
        size_t p = s.find("\"" + key + "\"");
        if (p == std::string::npos) return fallback;
        p = s.find(':', p);
        if (p == std::string::npos) return fallback;
        try { return std::stod(s.substr(p + 1)); } catch (...) { return fallback; }
    }
    std::string peerJsonStr(const std::string& s, const std::string& key) {
        size_t p = s.find("\"" + key + "\"");
        if (p == std::string::npos) return "";
        p = s.find(':', p);
        if (p == std::string::npos) return "";
        p = s.find('"', p);
        if (p == std::string::npos) return "";
        size_t e = s.find('"', p + 1);
        if (e == std::string::npos) return "";
        return s.substr(p + 1, e - p - 1);
    }
    std::string peerJsonArray(const std::string& s, const std::string& key) {
        size_t p = s.find("\"" + key + "\"");
        if (p == std::string::npos) return "[]";
        p = s.find('[', p);
        if (p == std::string::npos) return "[]";
        int depth = 0;
        for (size_t i = p; i < s.size(); i++) {
            if (s[i] == '[') depth++;
            else if (s[i] == ']') { depth--; if (depth == 0) return s.substr(p, i - p + 1); }
        }
        return "[]";
    }
    std::string urlHost(const std::string& url) {
        std::string u = url;
        size_t s = u.find("://");
        if (s != std::string::npos) u = u.substr(s + 3);
        size_t slash = u.find('/');
        if (slash != std::string::npos) u = u.substr(0, slash);
        return u;
    }
    // Re-parse an UNTRUSTED nodes[] array from a peer / discovered pool and rebuild
    // it from a strict whitelist (pool host + numeric lat/lon + escaped city/country),
    // capping the count. Previously the peer's array was tagged with a naive
    // brace-replace and spliced VERBATIM into our public /pool/stats.json, so a
    // hostile pool could return broken JSON (corrupting the endpoint for everyone)
    // or inject markup that the landing-page map renders (stored XSS). jsoncpp is a
    // hardened parser; anything malformed or off-whitelist yields "[]". (B-POOL2)
    // Caps on what another pool may send us. stats/status/list/ledger replies are a few KB; the
    // permanent-asset list is the one big reply. Without a cap a hostile pool could stream
    // until the timeout into memory, and jsoncpp then builds a tree from all of it.
    const size_t PEER_REPLY_MAX_BYTES = 2 * 1024 * 1024;
    const size_t PEER_ASSETS_MAX_BYTES = 64 * 1024 * 1024;

    std::string sanitizeNodesArray(const std::string& rawArr, const std::string& poolHost) {
        const size_t MAX_NODES = 500;      // a peer can't bloat our public json
        Json::CharReaderBuilder rb;
        // jsoncpp THROWS (Json::RuntimeError) past its nesting limit (default 1000) instead of
        // returning false. This runs on the discovery and peer threads, where an escaped
        // exception terminates the whole pool, so a hostile "pool" answering with ~1000 '['
        // took the pool down. A node list is 2 levels deep; cap far below the default and
        // treat any parser exception as "no nodes".
        rb["stackLimit"] = 16;
        Json::Value root;
        std::string errs;
        std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
        try {
            if (!reader->parse(rawArr.data(), rawArr.data() + rawArr.size(), &root, &errs) || !root.isArray())
                return "[]";
        } catch (const std::exception&) {
            return "[]";
        }
        const std::string tagHost = jsonEscape(poolHost);
        std::string out = "[";
        bool first = true;
        size_t n = 0;
        for (const auto& node : root) {
            if (n >= MAX_NODES) break;
            if (!node.isObject() || !node.isMember("lat") || !node.isMember("lon")) continue;
            const Json::Value& lat = node["lat"];
            const Json::Value& lon = node["lon"];
            if (!lat.isNumeric() || !lon.isNumeric()) continue;
            double dlat = lat.asDouble(), dlon = lon.asDouble();
            if (!(dlat >= -90.0 && dlat <= 90.0 && dlon >= -180.0 && dlon <= 180.0)) continue;  // also rejects NaN
            std::string city = (node.isMember("city") && node["city"].isString()) ? node["city"].asString() : "";
            std::string country = (node.isMember("country") && node["country"].isString()) ? node["country"].asString() : "";
            if (city.size() > 100) city.resize(100);
            if (country.size() > 100) country.resize(100);
            char buf[64];
            if (!first) out += ",";
            first = false;
            out += "{\"pool\":\"" + tagHost + "\",\"lat\":";
            snprintf(buf, sizeof(buf), "%.6f", dlat); out += buf;
            out += ",\"lon\":";
            snprintf(buf, sizeof(buf), "%.6f", dlon); out += buf;
            out += ",\"city\":\"" + jsonEscape(city) + "\",\"country\":\"" + jsonEscape(country) + "\"}";
            n++;
        }
        out += "]";
        return out;
    }
    // ASCII -> lowercase hex (for OP_RETURN data).
    std::string toHex(const std::string& s) {
        static const char* H = "0123456789abcdef";
        std::string o;
        o.reserve(s.size() * 2);
        for (unsigned char c: s) { o += H[c >> 4]; o += H[c & 0xF]; }
        return o;
    }
    // Decode a DigiStamp OP_RETURN scriptPubKey hex ("...DGSP1<url>") -> url or "".
    std::string decodeAnnouncement(const std::string& hex) {
        size_t m = hex.find("4447535031");   // "DGSP1"
        if (m == std::string::npos) return "";
        std::string urlHex = hex.substr(m + 10);
        std::string url;
        for (size_t i = 0; i + 1 < urlHex.size(); i += 2) {
            int b = 0;
            try { b = std::stoi(urlHex.substr(i, 2), nullptr, 16); } catch (...) { break; }
            if (b < 0x20 || b > 0x7e) break;   // stop at end of the pushed data
            url += (char) b;
        }
        if (url.rfind("http", 0) != 0) return "";
        return url;
    }
}

void PoolServer::setPeers(const std::vector<std::string>& peers, const std::string& token) {
    _peers.clear();
    for (std::string u: peers) {
        while (!u.empty() && (u.back() == '/' || u.back() == ' ')) u.pop_back();
        if (!u.empty()) _peers.push_back(u);
    }
    _peerToken = token;
}

bool PoolServer::peerAuthOk(const std::string& query) const {
    if (_peerToken.empty()) return true;   // no token configured = open peer API
    return PeerIdent::constTimeEquals(queryParam(query, "token"), _peerToken);
}

std::vector<PoolServer::PeerState> PoolServer::getPeerStates() {
    std::vector<PeerState> out;
    std::lock_guard<std::mutex> lk(_peerMutex);
    for (const auto& kv: _peerStates) out.push_back(kv.second);
    return out;
}

void PoolServer::handlePeerStatus(const std::string& query, int& outStatus, std::string& outBody) {
    if (!peerAuthOk(query)) { outStatus = 403; outBody = "{\"error\":\"bad peer token\"}"; return; }
    std::string nodesJson;
    double treasury, available;
    {
        std::lock_guard<std::mutex> lk(_statsMutex);
        nodesJson = _cachedNodesJson;
        treasury = _cachedTreasuryBalance;
        available = _cachedAvailable;
    }
    int64_t hourAgo = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count() - 3600;
    std::ostringstream js;
    js.setf(std::ios::fixed);
    js.precision(8);
    js << "{\"version\":\"" << jsonEscape(VERSION_STRING) << "\","
       << "\"nodesVerified\":" << _db.countVerifiedSince(hourAgo) << ","
       << "\"nodesActive\":" << _db.countActiveNodes() << ","
       << "\"nodesTotal\":" << _db.countTotalNodes() << ","
       << "\"permanentAssets\":" << _db.countPermanentAssets() << ","
       << "\"treasuryBalance\":" << treasury << ","
       << "\"available\":" << available << ","
       << "\"paidTotal\":" << _db.getPaidTotalDgb() << ","
       << "\"paidCount\":" << _db.getPaidCount() << ","
       << "\"lastPayoutAt\":" << _db.getLastPayoutAt() << ","
       << "\"payoutsEnabled\":" << (_payoutsEnabled.load() ? "true" : "false") << ","
       << "\"nodes\":" << nodesJson << "}";
    outBody = js.str();
}

void PoolServer::handlePeerLedger(const std::string& query, int& outStatus, std::string& outBody) {
    if (!peerAuthOk(query)) { outStatus = 403; outBody = "{\"error\":\"bad peer token\"}"; return; }
    auto rows = _db.getRecentPayouts(500);
    std::ostringstream js;
    js.setf(std::ios::fixed);
    js.precision(8);
    js << "[";
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) js << ",";
        js << "{\"address\":\"" << jsonEscape(rows[i].payoutAddress) << "\","
           << "\"amount\":" << (rows[i].amountDgbSat / 100000000.0) << ","
           << "\"paidAt\":" << rows[i].paidAt << "}";
    }
    js << "]";
    outBody = js.str();
}

void PoolServer::handlePeerAssets(const std::string& query, int& outStatus, std::string& outBody) {
    if (!peerAuthOk(query)) { outStatus = 403; outBody = "{\"error\":\"bad peer token\"}"; return; }
    auto assets = _db.getAllPermanentAssets();
    std::ostringstream js;
    js << "[";
    for (size_t i = 0; i < assets.size(); i++) {
        if (i) js << ",";
        js << "{\"a\":\"" << jsonEscape(assets[i].assetId) << "\","
           << "\"t\":\"" << jsonEscape(assets[i].txHash) << "\","
           << "\"c\":\"" << jsonEscape(assets[i].cid) << "\"}";
    }
    js << "]";
    outBody = js.str();
}

bool PoolServer::fetchPeerPaidAddresses(const std::string& peerUrl, int64_t windowSeconds,
                                        std::map<std::string, int64_t>& outAddrToPaidAt) {
    std::string url = peerUrl + "/peer/ledger";
    if (!_peerToken.empty()) url += "?token=" + _peerToken;
    std::string body;
    try { body = CurlHandler::get(url, 8000, PEER_REPLY_MAX_BYTES); } catch (...) { return false; }
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
    int64_t cutoff = now - windowSeconds;
    size_t p = 0;
    while ((p = body.find('{', p)) != std::string::npos) {
        size_t end = body.find('}', p);
        if (end == std::string::npos) break;
        std::string obj = body.substr(p, end - p + 1);
        std::string addr = peerJsonStr(obj, "address");
        int64_t paidAt = (int64_t) peerJsonNum(obj, "paidAt", 0);
        if (!addr.empty() && paidAt >= cutoff) {
            auto it = outAddrToPaidAt.find(addr);
            if (it == outAddrToPaidAt.end() || paidAt > it->second) outAddrToPaidAt[addr] = paidAt;
        }
        p = end + 1;
    }
    return true;
}

void PoolServer::peerSyncLoop() {
    const int cycleSec = 900;   // 15 min between full sync cycles
    while (_peerRunning.load()) {
      // As in discoveryLoop: peer data must never be able to end the process.
      try {
        for (const auto& peer: _peers) {
            if (!_peerRunning.load()) break;
            PeerState st;
            st.url = peer;
            std::string statusBody;
            bool ok = false;
            try {
                std::string url = peer + "/peer/status";
                if (!_peerToken.empty()) url += "?token=" + _peerToken;
                statusBody = CurlHandler::get(url, 8000, PEER_REPLY_MAX_BYTES);
                ok = statusBody.find("\"nodesActive\"") != std::string::npos;
            } catch (...) { ok = false; }

            std::string taggedNodes = "[]";
            if (ok) {
                st.up = true;
                st.lastSeen = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count();
                st.version = peerJsonStr(statusBody, "version");
                st.nodesActive = (unsigned int) peerJsonNum(statusBody, "nodesActive", 0);
                st.treasuryBalance = peerJsonNum(statusBody, "treasuryBalance", 0);
                st.paidTotal = peerJsonNum(statusBody, "paidTotal", 0);
                // Sanitize (jsoncpp parse + whitelist + escape + cap) this
                // UNTRUSTED peer's nodes before it reaches our public map. (B-POOL2)
                taggedNodes = sanitizeNodesArray(peerJsonArray(statusBody, "nodes"), urlHost(peer));
            }
            {
                std::lock_guard<std::mutex> lk(_peerMutex);
                if (!ok && _peerStates.count(peer)) { st = _peerStates[peer]; st.up = false; }
                _peerStates[peer] = st;
                if (ok) _peerNodesJson[peer] = taggedNodes;
            }

            // Mirror the peer's permanent list (INSERT OR IGNORE - idempotent).
            if (_peerRunning.load()) {
                try {
                    std::string url = peer + "/peer/assets";
                    if (!_peerToken.empty()) url += "?token=" + _peerToken;
                    std::string assets = CurlHandler::get(url, 15000, PEER_ASSETS_MAX_BYTES);
                    unsigned int page = _db.getWritablePage();
                    size_t p = 0;
                    while ((p = assets.find('{', p)) != std::string::npos) {
                        size_t end = assets.find('}', p);
                        if (end == std::string::npos) break;
                        std::string obj = assets.substr(p, end - p + 1);
                        std::string c = peerJsonStr(obj, "c");
                        if (!c.empty()) _db.insertPermanentAsset(peerJsonStr(obj, "a"), peerJsonStr(obj, "t"), c, page);
                        p = end + 1;
                    }
                } catch (...) {}
            }
        }
      } catch (const std::exception& e) {
        PoolLog::line(std::string("WARNING: peer sync cycle failed: ") + e.what());
      } catch (...) {
        PoolLog::line("WARNING: peer sync cycle failed");
      }
        for (int i = 0; i < cycleSec && _peerRunning.load(); i++)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

// ===========================================================================
//  Discovery - seed + gossip -> a DISPLAY-ONLY directory of pools. Open (no
//  token). Discovered pools are shown on the map/network view but are NEVER
//  used for list-mirroring or payout-dedup (that stays gated to poolpeers).
// ===========================================================================
void PoolServer::setDiscovery(const std::string& publicUrl, const std::string& seed) {
    std::string u = publicUrl;
    while (!u.empty() && (u.back() == '/' || u.back() == ' ')) u.pop_back();
    _publicUrl = u;
    std::string s = seed;
    while (!s.empty() && (s.back() == '/' || s.back() == ' ')) s.pop_back();
    _seed = s;
}

// Fetch a pool's PUBLIC /pool/stats.json, confirm it looks like a pool, and fill
// a directory entry (+ its map nodes, tagged by host). No token - public data.
bool PoolServer::probePool(const std::string& url, DiscoveredPool& out, std::string& outNodesJson) {
    std::string body;
    try { body = CurlHandler::get(url + "/pool/stats.json", 8000, PEER_REPLY_MAX_BYTES); } catch (...) { return false; }
    if (body.find("\"activeNodes\"") == std::string::npos || body.find("\"donationAddress\"") == std::string::npos)
        return false;
    out.url = url;
    out.up = true;
    out.lastSeen = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
    out.nodesActive = (unsigned int) peerJsonNum(body, "activeNodes", 0);
    out.treasuryBalance = peerJsonNum(body, "treasuryBalance", 0);
    // Sanitize the UNTRUSTED discovered pool's nodes before it reaches our
    // public map (jsoncpp parse + whitelist + escape + cap). (B-POOL2)
    outNodesJson = sanitizeNodesArray(peerJsonArray(body, "nodes"), urlHost(url));
    return true;
}

void PoolServer::discoveryLoop() {
    const int cycleSec = 600;   // 10 min
    const size_t MAX_DIR = 1000;
    while (_discoveryRunning.load()) {
      // Everything a cycle touches comes from other pools. An exception escaping a std::thread
      // calls std::terminate and ends the whole pool, so a failed cycle is logged and skipped.
      try {
        // Gossip sources: seed + trusted peers + everything already discovered.
        std::vector<std::string> sources;
        if (!_seed.empty()) sources.push_back(_seed);
        for (const auto& p: _peers) sources.push_back(p);
        {
            std::lock_guard<std::mutex> lk(_peerMutex);
            for (const auto& kv: _directory) sources.push_back(kv.first);
        }
        // Announce ourselves to the seed (best-effort).
        if (!_seed.empty() && !_publicUrl.empty()) {
            try {
                std::string resp;
                CurlHandler::postJson(_seed + "/peer/announce", "{\"url\":\"" + _publicUrl + "\"}", resp, 8000);
            } catch (...) {}
        }
        // On-chain: announce ourselves (weekly) so seedless pools can find us.
        onchainAnnounce();

        // Pull each source's /peer/list; collect new pool URLs.
        std::set<std::string> toProbe;
        for (const auto& src: sources) {
            if (!_discoveryRunning.load()) break;
            std::string listBody;
            try { listBody = CurlHandler::get(src + "/peer/list", 8000, PEER_REPLY_MAX_BYTES); } catch (...) { continue; }
            std::string arr = peerJsonArray(listBody, "pools");
            size_t p = 0;
            while ((p = arr.find('"', p)) != std::string::npos) {
                size_t e = arr.find('"', p + 1);
                if (e == std::string::npos) break;
                std::string u = arr.substr(p + 1, e - p - 1);
                p = e + 1;
                if (u.empty() || u == _publicUrl) continue;
                if (!PeerIdent::isSafePoolUrl(u)) continue;
                toProbe.insert(u);
                if (toProbe.size() >= MAX_DIR) break;
            }
        }
        // URLs announced to us since the last cycle (POST /peer/announce).
        {
            std::lock_guard<std::mutex> lk(_peerMutex);
            toProbe.insert(_announceQueue.begin(), _announceQueue.end());
            _announceQueue.clear();
        }
        // On-chain: scan new blocks for peer announcements (seedless discovery).
        onchainScan(toProbe);
        for (auto it = toProbe.begin(); it != toProbe.end();)
            it = PeerIdent::isSafePoolUrl(*it) ? std::next(it) : toProbe.erase(it);

        // Probe + refresh the directory.
        for (const auto& u: toProbe) {
            if (!_discoveryRunning.load()) break;
            DiscoveredPool dp;
            std::string nodes;
            if (probePool(u, dp, nodes)) {
                std::lock_guard<std::mutex> lk(_peerMutex);
                if (_directory.size() < MAX_DIR || _directory.count(u)) {
                    _directory[u] = dp;
                    _directoryNodesJson[u] = nodes;
                }
            }
        }
        // Prune pools not re-validated in 24h.
        int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count();
        {
            std::lock_guard<std::mutex> lk(_peerMutex);
            for (auto it = _directory.begin(); it != _directory.end();) {
                if (now - it->second.lastSeen > 24 * 3600) {
                    _directoryNodesJson.erase(it->first);
                    it = _directory.erase(it);
                } else { ++it; }
            }
        }
      } catch (const std::exception& e) {
        PoolLog::line(std::string("WARNING: pool discovery cycle failed: ") + e.what());
      } catch (...) {
        PoolLog::line("WARNING: pool discovery cycle failed");
      }
        for (int i = 0; i < cycleSec && _discoveryRunning.load(); i++)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void PoolServer::handlePeerList(const std::string& /*query*/, int& /*outStatus*/, std::string& outBody) {
    std::vector<std::string> pools;
    std::set<std::string> seen;
    auto add = [&](const std::string& u) { if (!u.empty() && !seen.count(u)) { seen.insert(u); pools.push_back(u); } };
    add(_publicUrl);
    for (const auto& p: _peers) add(p);
    {
        std::lock_guard<std::mutex> lk(_peerMutex);
        for (const auto& kv: _directory) add(kv.first);
    }
    std::ostringstream js;
    js << "{\"pools\":[";
    for (size_t i = 0; i < pools.size(); i++) { if (i) js << ","; js << "\"" << jsonEscape(pools[i]) << "\""; }
    js << "]}";
    outBody = js.str();
}

void PoolServer::handlePeerAnnounce(const std::string& body, int& outStatus, std::string& outBody) {
    std::string url = peerJsonStr(body, "url");
    while (!url.empty() && url.back() == '/') url.pop_back();
    // A public http(s) host only: the pool fetches this URL, so a loopback or
    // LAN address would let anyone make it poke its own kubo API or Core RPC.
    if (!PeerIdent::isSafePoolUrl(url)) {
        outStatus = 400;
        outBody = "{\"error\":\"url must be a public http(s) address\"}";
        return;
    }
    if (url == _publicUrl) { outBody = "{\"ok\":true}"; return; }
    // Queue it; the discovery thread probes /pool/stats.json on its next cycle
    // and lists it only if it answers as a pool. Probing here held a request
    // worker for up to 8 s per call, and 8 workers is the whole server.
    {
        std::lock_guard<std::mutex> lk(_peerMutex);
        if (!_directory.count(url) && _announceQueue.size() >= MAX_ANNOUNCE_QUEUE) {
            outStatus = 503;
            outBody = "{\"error\":\"too many announcements waiting - try again later\"}";
            return;
        }
        if (!_directory.count(url)) _announceQueue.insert(url);
    }
    outStatus = 202;
    outBody = "{\"ok\":true,\"queued\":true}";
}

// ===========================================================================
//  On-chain discovery (phase 2): a pool ANNOUNCES its public URL in a DigiByte
//  OP_RETURN (weekly) and SCANS new blocks for others' announcements, so pools
//  find each other with NO seed. Still display-only - a scanned URL is only
//  listed after probePool() validates it. Announcing costs a tiny tx fee and
//  needs the pool wallet; scanning is read-only. All best-effort: any RPC error
//  just skips this round.
// ===========================================================================
std::string PoolServer::rpcRaw(const std::string& method, const std::string& paramsJson) {
    if (_rpcUser.empty()) return "";
    std::string body = "{\"jsonrpc\":\"1.0\",\"id\":\"pooldisc\",\"method\":\"" + method +
                       "\",\"params\":" + paramsJson + "}";
    std::string url = CoreRpc::url(_rpcUser, _rpcPass, _rpcPort);
    std::string resp;
    try { CurlHandler::postJson(url, body, resp, 15000); } catch (...) { return ""; }
    return resp;
}

std::string PoolServer::doOnchainAnnounce(bool force) {
    if (_publicUrl.empty()) return "error: poolpublicurl not set";
    if (_rpcUser.empty()) return "error: no DigiByte Core RPC configured (rpcuser)";
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
    int64_t last = 0;
    try { last = std::stoll(_db.getConfig("lastOnchainAnnounce", "0")); } catch (...) {}
    if (!force) {
        if (now - last < 7 * 24 * 3600) return "skipped: already announced within the last week";
    } else if (now - last < 3600) {
        //force (/peer/testannounce) skips the weekly limit, and every pool holding the shared
        //peer token can call it: unlimited, each call spent a fee from this pool's treasury
        return "skipped: announced less than an hour ago";
    }
    std::string data = "DGSP1" + _publicUrl;
    if (data.size() > 78) return "error: url too long for an OP_RETURN (max ~73 chars)";
    std::string dataHex = toHex(data);

    std::string rawHex = jsonField(rpcRaw("createrawtransaction", "[[],[{\"data\":\"" + dataHex + "\"}]]"), "result");
    if (rawHex.empty() || rawHex == "null") return "error: createrawtransaction failed";
    std::string fundedHex = jsonField(rpcRaw("fundrawtransaction", "[\"" + rawHex + "\"]"), "hex");
    if (fundedHex.empty()) return "error: fundrawtransaction failed (pool wallet empty, or RPC error)";
    // Serialize the unlock -> sign -> send -> lock sequence against the payout
    // path (which also drives this wallet) so the two can't walletlock each other
    // mid-spend (-13). Held until this function returns. (B-POOL3)
    std::lock_guard<std::mutex> walletGuard(poolWalletMutex());
    if (!_walletPass.empty()) rpcRaw("walletpassphrase", "[\"" + jsonEscape(_walletPass) + "\",60]");
    std::string signedHex = jsonField(rpcRaw("signrawtransactionwithwallet", "[\"" + fundedHex + "\"]"), "hex");
    if (signedHex.empty()) { if (!_walletPass.empty()) rpcRaw("walletlock", "[]"); return "error: sign failed (wallet locked? set poolwalletpassphrase)"; }
    std::string txid = jsonField(rpcRaw("sendrawtransaction", "[\"" + signedHex + "\"]"), "result");
    if (!_walletPass.empty()) rpcRaw("walletlock", "[]");
    if (txid.empty() || txid == "null") return "error: sendrawtransaction failed";
    _db.setConfig("lastOnchainAnnounce", std::to_string(now));
    return txid;   // success
}

void PoolServer::onchainAnnounce() {
    if (!_onchain) return;
    doOnchainAnnounce(false);   // weekly-gated, best-effort
}

void PoolServer::handlePeerTestAnnounce(const std::string& query, int& outStatus, std::string& outBody) {
    // Strict gate - this spends a tiny fee, so require a matching token even if
    // the peer API is otherwise open.
    if (_peerToken.empty() || !PeerIdent::constTimeEquals(queryParam(query, "token"), _peerToken)) {
        outStatus = 403;
        outBody = "{\"error\":\"set poolpeertoken and pass ?token=<it> to use this\"}";
        return;
    }
    std::string r = doOnchainAnnounce(true);
    bool ok = (r.rfind("error:", 0) != 0 && r.rfind("skipped:", 0) != 0);
    outBody = ok ? ("{\"ok\":true,\"txid\":\"" + jsonEscape(r) + "\"}")
                 : ("{\"ok\":false,\"result\":\"" + jsonEscape(r) + "\"}");
}

void PoolServer::onchainScan(std::set<std::string>& out) {
    if (!_onchain || _rpcUser.empty()) return;
    long tip = (long) rpcNumber(_rpcUser, _rpcPass, _rpcPort, "getblockcount", "[]");
    if (tip <= 0) return;
    std::string lastStr = _db.getConfig("lastOnchainScanHeight", "");
    if (lastStr.empty()) {
        //first run: forward-only (don't back-scan the whole chain).  The starting point has to be
        //saved here - left unsaved, every cycle started again from the new tip with nothing to
        //scan, and no block was ever read
        _db.setConfig("lastOnchainScanHeight", std::to_string(tip));
        return;
    }
    long last = tip;
    try { last = std::stol(lastStr); } catch (...) { last = tip; }
    const long MAXPERCYCLE = 60;
    long to = std::min(tip, last + MAXPERCYCLE);
    for (long h = last + 1; h <= to && _discoveryRunning.load(); h++) {
        std::string hash = jsonField(rpcRaw("getblockhash", "[" + std::to_string(h) + "]"), "result");
        if (hash.empty() || hash == "null") break;
        std::string rb = rpcRaw("getblock", "[\"" + hash + "\",2]");
        size_t p = 0;
        while ((p = rb.find("44475350", p)) != std::string::npos) {   // "DGSP"
            size_t start = rb.rfind('"', p);
            size_t end = rb.find('"', p);
            if (start != std::string::npos && end != std::string::npos && end > start) {
                std::string u = decodeAnnouncement(rb.substr(start + 1, end - start - 1));
                if (!u.empty() && u != _publicUrl) out.insert(u);
            }
            p += 8;
        }
    }
    if (to > last) _db.setConfig("lastOnchainScanHeight", std::to_string(to));
}

// Parse the page number out of /permanent/<page>.json and serve that page's
// asset->CID work list from the db. Returns 400 on a malformed path or an
// unparseable page number.
void PoolServer::handlePermanent(const std::string& path, int& outStatus, std::string& outBody) {
    // /permanent/<page>.json
    const std::string prefix = "/permanent/";
    const std::string suffix = ".json";
    if (path.size() <= prefix.size() + suffix.size()) {
        outStatus = 400;
        outBody = "{\"error\":\"bad path\"}";
        return;
    }
    std::string pageStr = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    unsigned int page = 0;
    try {
        page = (unsigned int) std::stoul(pageStr);
    } catch (...) {
        outStatus = 400;
        outBody = "{\"error\":\"bad page\"}";
        return;
    }
    outBody = _db.buildPermanentPageJson(page);
}

// POST /permanent/add — token-gated. Adds an asset's CIDs to the permanent
// list (on the current open frontier page) so pool nodes pin + re-serve them.
// Body JSON: {"token":"..","assetId":"La..","txHash":"<txid>","cids":"cid1,cid2"}.
// cids is a comma-separated list (avoids a JSON-array parser). Idempotent via
// INSERT OR IGNORE, so re-posting the same asset is a harmless no-op.
void PoolServer::handlePermanentAdd(const std::string& body, int& outStatus, std::string& outBody) {
    // Disabled unless the operator set a token in pool.cfg.
    if (_ingestToken.empty()) {
        outStatus = 403;
        outBody = "{\"error\":\"ingestion disabled: set pooladmintoken in pool.cfg\"}";
        return;
    }
    std::string token = jsonField(body, "token");
    // Constant-time compare, so reply timing does not leak how much of a guess is right.
    if (!PeerIdent::constTimeEquals(token, _ingestToken)) {
        outStatus = 403;
        outBody = "{\"error\":\"forbidden\"}";
        return;
    }

    std::string assetId = jsonField(body, "assetId");
    std::string txHash = jsonField(body, "txHash");
    std::string cidsRaw = jsonField(body, "cids");
    if (assetId.empty() || txHash.empty() || cidsRaw.empty()) {
        outStatus = 400;
        outBody = "{\"error\":\"assetId, txHash and cids (comma-separated) are required\"}";
        return;
    }

    // Split the comma-separated CID list, trimming whitespace.
    std::vector<std::string> cids;
    size_t start = 0;
    while (start <= cidsRaw.size()) {
        size_t comma = cidsRaw.find(',', start);
        std::string piece = (comma == std::string::npos)
                                ? cidsRaw.substr(start)
                                : cidsRaw.substr(start, comma - start);
        size_t a = piece.find_first_not_of(" \t\r\n");
        size_t b = piece.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) cids.push_back(piece.substr(a, b - a + 1));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    if (cids.empty()) {
        outStatus = 400;
        outBody = "{\"error\":\"cids contained no valid entries\"}";
        return;
    }

    unsigned int page = _db.getWritablePage();
    int added = 0;
    for (const auto& cid : cids) {
        try {
            _db.insertPermanentAsset(assetId, txHash, cid, page);
            added++;
        } catch (...) {
            // best-effort per CID; keep going
        }
    }
    outBody = "{\"ok\":true,\"page\":" + std::to_string(page) +
              ",\"added\":" + std::to_string(added) + "}";
}

// POST /permanent/remove, token-gated. The inverse of /permanent/add, which
// did not have one.
//
// Two modes, and the second is the reason this exists:
//
//   {"token":"..","cids":"cid1,cid2"}   remove those exact CIDs
//   {"token":"..","malformed":"true"}   remove every row whose cid cannot be a
//                                       CID, because it holds a character no
//                                       CID has
//
// The malformed sweep cleans up after a publisher that sent "ipfs://<cid>"
// instead of a bare CID. Those rows are inert (the fetcher asks IPFS for
// something that is not a CID and moves on) but /permanent/add is
// INSERT OR IGNORE with no inverse, so until now they were permanent in the
// literal sense, sitting in every page body and making the list look wrong to
// anybody reading it.
//
// Two things an operator should know before using this:
//
//   A page already marked done may be one that nodes have mirrored. Removing a
//   row from it will not un-pin anything (nothing could pin these), but a peer
//   pool that mirrored our list before the cleanup still has the row, and
//   /peer/assets mirroring is INSERT OR IGNORE in both directions, so a
//   malformed row can come BACK from a peer. Run the sweep after the publisher
//   is fixed, not before, or it will simply refill.
//
//   Removing a CID does not remove the asset. An asset with one good CID and
//   one malformed one keeps the good one and stays pinnable.
void PoolServer::handlePermanentRemove(const std::string& body, int& outStatus, std::string& outBody) {
    // Same gate as /permanent/add: disabled entirely unless the operator set a
    // token in pool.cfg.
    if (_ingestToken.empty()) {
        outStatus = 403;
        outBody = "{\"error\":\"ingestion disabled: set pooladmintoken in pool.cfg\"}";
        return;
    }
    std::string token = jsonField(body, "token");
    if (!PeerIdent::constTimeEquals(token, _ingestToken)) {
        outStatus = 403;
        outBody = "{\"error\":\"forbidden\"}";
        return;
    }

    std::string malformed = jsonField(body, "malformed");
    std::string cidsRaw = jsonField(body, "cids");

    // The sweep and an explicit list are mutually exclusive on purpose. Asking
    // for both is ambiguous about which answer the count refers to, and a
    // delete endpoint is the wrong place to guess.
    bool wantsSweep = (malformed == "true" || malformed == "1");
    if (wantsSweep && !cidsRaw.empty()) {
        outStatus = 400;
        outBody = "{\"error\":\"send either cids or malformed, not both\"}";
        return;
    }

    if (wantsSweep) {
        unsigned int removed = 0;
        try {
            removed = _db.removeMalformedPermanentCids();
        } catch (const std::exception& e) {
            outStatus = 500;
            outBody = std::string("{\"error\":\"") + e.what() + "\"}";
            return;
        }
        outBody = "{\"ok\":true,\"mode\":\"malformed\",\"removed\":" +
                  std::to_string(removed) + "}";
        return;
    }

    if (cidsRaw.empty()) {
        outStatus = 400;
        outBody = "{\"error\":\"cids (comma-separated) or malformed:true is required\"}";
        return;
    }

    // Split the comma-separated list, trimming whitespace. Same shape as
    // /permanent/add, so the two endpoints take their input the same way.
    std::vector<std::string> cids;
    size_t start = 0;
    while (start <= cidsRaw.size()) {
        size_t comma = cidsRaw.find(',', start);
        std::string piece = (comma == std::string::npos)
                                ? cidsRaw.substr(start)
                                : cidsRaw.substr(start, comma - start);
        size_t a = piece.find_first_not_of(" \t\r\n");
        size_t b = piece.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) cids.push_back(piece.substr(a, b - a + 1));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    if (cids.empty()) {
        outStatus = 400;
        outBody = "{\"error\":\"cids contained no valid entries\"}";
        return;
    }

    unsigned int removed = 0;
    try {
        removed = _db.removePermanentCids(cids);
    } catch (const std::exception& e) {
        outStatus = 500;
        outBody = std::string("{\"error\":\"") + e.what() + "\"}";
        return;
    }
    // "requested" alongside "removed" so a caller can see that a CID it asked
    // about was not there, rather than reading 0 as a failure.
    outBody = "{\"ok\":true,\"mode\":\"cids\",\"requested\":" +
              std::to_string(cids.size()) + ",\"removed\":" +
              std::to_string(removed) + "}";
}

// Handle a node keepalive: parse the form-encoded body, and if it carries both
// a payout address and peerId, upsert the node (recording clientIp for the
// map). Always replies with mctrivia's exact expected sentinel string, which
// existing clients treat as success.
//
// A registered node (its secret matches) also gets a storage challenge in the
// same reply, as a "challenge" field beside the sentinel. Older clients look
// only for the sentinel text, so they are unaffected; a client that knows the
// field answers it on POST /proof. See StoragePlan.h.
void PoolServer::handleKeepalive(const std::string& body, const std::string& clientIp, bool localRequest, std::string& outBody) {
    // The C++ client posts form-encoded: address=...&peerId=...&visible=v&secret=...
    auto form = parseFormBody(body);
    auto addrIt = form.find("address");
    auto peerIt = form.find("peerId");
    std::string challenge, identityNonce;
    if (addrIt != form.end() && peerIt != form.end()
        && !addrIt->second.empty() && !peerIt->second.empty()) {
        try {
            auto secIt = form.find("secret");
            std::string secret = (secIt != form.end()) ? secIt->second : "";
            if (registerNode(peerIt->second, addrIt->second, secret, clientIp, localRequest) &&
                _db.nodeSecretMatches(peerIt->second, secret))
                challenge = challengeFor(peerIt->second);
            // Not proven yet (or refused because someone else claimed this id
            // first): offer a nonce, so the real node can prove itself. Not
            // for an id another secret has already proven (see
            // identityNonceAllowed), nor for an address it may not register.
            std::string id = PeerIdent::extractPeerId(peerIt->second);
            if (!_identityApi.empty() && !secret.empty() && secret.size() <= 128 &&
                PeerIdent::isValidRegistration(peerIt->second) &&
                !refusedAddress(peerIt->second, localRequest) &&
                !_db.identityProven(id, secret) && _db.identityNonceAllowed(id, secret))
                identityNonce = identityNonceFor(id, secret, clientIp);
        } catch (...) {}
    }
    // Match mctrivia's server response exactly — existing clients parse it
    // as the expected-ok sentinel. Don't "fix" this string.
    outBody = "{\"error\":\"unsubscribe failed will time out anyways\"";
    if (!challenge.empty()) outBody += ",\"challenge\":" + challenge;
    if (!identityNonce.empty()) outBody += ",\"identity\":{\"nonce\":\"" + identityNonce + "\"}";
    outBody += "}";
}

bool PoolServer::refusedAddress(const std::string& peerId, bool localRequest) {
    // The pool box's own node may advertise a loopback/LAN address (when its
    // public-IP lookup fails it falls back to whatever kubo lists); the
    // verifier never dials that one, it recognises its own kubo's id.
    return !localRequest && PeerIdent::advertisesPrivateAddress(peerId);
}

bool PoolServer::admitNewRow(const std::string& clientIp) {
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
    std::string key = PeerIdent::rateLimitKey(clientIp);
    std::lock_guard<std::mutex> lk(_regMutex);
    if (_newRowsByIp.size() >= MAX_TRACKED_IPS && !_newRowsByIp.count(key)) {
        // Memory bound. Forget addresses whose last new row is over a day old
        // (their limit has lapsed anyway); if that frees too little, the ones
        // idle longest. Clearing the whole map used to reset every limit,
        // which a script could trigger on purpose.
        std::vector<std::pair<int64_t, std::string>> idle;
        for (auto it = _newRowsByIp.begin(); it != _newRowsByIp.end();) {
            int64_t last = it->second.empty() ? 0 : it->second.back();
            if (last < now - 86400) { it = _newRowsByIp.erase(it); continue; }
            idle.emplace_back(last, it->first);
            ++it;
        }
        if (_newRowsByIp.size() >= MAX_TRACKED_IPS) {
            size_t drop = _newRowsByIp.size() - MAX_TRACKED_IPS * 9 / 10;
            std::nth_element(idle.begin(), idle.begin() + drop, idle.end());
            for (size_t i = 0; i < drop; i++) _newRowsByIp.erase(idle[i].second);
        }
    }
    auto& times = _newRowsByIp[key];
    times.erase(std::remove_if(times.begin(), times.end(), [now](int64_t t) { return t < now - 86400; }), times.end());
    if (times.size() >= NEW_ROWS_PER_IP_PER_DAY || _db.countNodesSeenSince(now - 7 * 86400) >= MAX_NODE_ROWS) {
        // Throttled under _regMutex, with a count of what was skipped so a flood
        // still shows up in the log.
        static int64_t lastWarn = 0;
        static unsigned int suppressed = 0;
        if (now - lastWarn > 300) {
            std::string tail = suppressed ? " (" + std::to_string(suppressed) + " more like this in the last 5 min not logged)" : "";
            lastWarn = now;
            suppressed = 0;
            PoolLog::line("WARNING: new node registration refused from " + clientIp +
                          " (more than " + std::to_string(NEW_ROWS_PER_IP_PER_DAY) +
                          " new registrations a day from one address, or the node table is full)" + tail);
        } else {
            suppressed++;
        }
        return false;
    }
    times.push_back(now);
    return true;
}

bool PoolServer::registerNode(const std::string& peerId, const std::string& payout,
                              const std::string& secret, const std::string& clientIp, bool localRequest) {
    if (!PeerIdent::isValidRegistration(peerId) || !PeerIdent::isPlausiblePayoutAddress(payout) ||
        secret.size() > 128)
        return false;

    // A new row costs a verifier probe every round for a week, so cap how fast
    // they can be made. Keepalives from known rows never touch the limit.
    bool allowNew = true;
    if (!_db.nodeExists(peerId)) {
        if (refusedAddress(peerId, localRequest)) {
            static std::atomic<int64_t> lastWarn{0};
            int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::system_clock::now().time_since_epoch()).count();
            int64_t prev = lastWarn.load();
            if (now - prev > 300 && lastWarn.compare_exchange_strong(prev, now))
                PoolLog::line("WARNING: refused registration " + peerId + " from " + clientIp +
                              " - it names a private/loopback address the pool can't (and won't) dial");
            return false;
        }
        allowNew = admitNewRow(clientIp);
    }
    auto r = _db.upsertNode(peerId, payout, secret, clientIp, allowNew);
    return r == PoolDatabase::Upsert::Inserted || r == PoolDatabase::Upsert::Updated;
}

namespace {
    std::string sha256Hex(const std::string& s) {
        SHA256 h;
        h.update(s);
        return SHA256::toString(h.digest());
    }
}

void PoolServer::eraseNonce(std::map<std::string, IdentityNonce>::iterator it) {
    _nonceOrder.erase({it->second.issuedAt, it->first});
    auto c = _noncesPerIp.find(it->second.ipKey);
    if (c != _noncesPerIp.end() && --c->second == 0) _noncesPerIp.erase(c);
    _identityNonces.erase(it);
}

std::string PoolServer::identityNonceFor(const std::string& id, const std::string& secret, const std::string& clientIp) {
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
    std::string key = id + "|" + sha256Hex(secret);
    std::string ipKey = PeerIdent::rateLimitKey(clientIp);
    std::lock_guard<std::mutex> lk(_identityMutex);
    // Expired nonces go first, oldest at the front of _nonceOrder.
    while (!_nonceOrder.empty() && now - _nonceOrder.begin()->first > NONCE_LIFE_SECONDS) {
        auto it = _identityNonces.find(_nonceOrder.begin()->second);
        if (it == _identityNonces.end()) _nonceOrder.erase(_nonceOrder.begin());
        else eraseNonce(it);
    }
    auto it = _identityNonces.find(key);
    if (it != _identityNonces.end()) {
        if (now - it->second.issuedAt < 600) return it->second.nonce;   // reuse while fresh
        eraseNonce(it);
    }
    // One address may hold only so many at once; past that it waits for its
    // own to expire rather than pushing out anyone else's.
    auto c = _noncesPerIp.find(ipKey);
    if (c != _noncesPerIp.end() && c->second >= NONCES_PER_IP) return "";
    while (_identityNonces.size() >= MAX_IDENTITY_NONCES && !_nonceOrder.empty()) {
        auto old = _identityNonces.find(_nonceOrder.begin()->second);
        if (old == _identityNonces.end()) _nonceOrder.erase(_nonceOrder.begin());
        else eraseNonce(old);
    }
    std::random_device rd;
    char buf[33];
    snprintf(buf, sizeof(buf), "%08x%08x%08x%08x", rd(), rd(), rd(), rd());
    _identityNonces[key] = {buf, now, ipKey};
    _nonceOrder.insert({now, key});
    _noncesPerIp[ipKey]++;
    return buf;
}

// POST /identity, form-encoded:
//   peerId=<registration string>&address=<payout>&secret=<secret to own the id>
//   &oldsecret=<secret being replaced, optional>&nonce=<from keepalive>&signature=<kubo key/sign>
// The signature is over PeerIdent::identityMessage(nonce, sha256(secret)) with
// the node's libp2p key. Checked by the pool's own kubo (key/verify), which
// takes the public key from the peer id itself, so nothing else is trusted.
void PoolServer::handleIdentity(const std::string& body, const std::string& clientIp, bool localRequest,
                                int& outStatus, std::string& outBody) {
    auto form = parseFormBody(body);
    auto field = [&](const char* k) { auto it = form.find(k); return it == form.end() ? std::string() : it->second; };
    std::string peerId = field("peerId"), address = field("address"), secret = field("secret");
    std::string oldSecret = field("oldsecret"), nonce = field("nonce"), signature = field("signature");
    outStatus = 403;
    if (_identityApi.empty()) {
        outStatus = 404;
        outBody = "{\"ok\":false,\"error\":\"identity proofs are off on this pool\"}";
        return;
    }
    if (!PeerIdent::isValidRegistration(peerId) || !PeerIdent::isPlausiblePayoutAddress(address) ||
        secret.size() < 16 || secret.size() > 128 || oldSecret.size() > 128 ||
        nonce.size() != 32 || !PeerIdent::isPlausibleSignature(signature)) {
        outStatus = 400;
        outBody = "{\"ok\":false,\"error\":\"malformed proof (a secret of 16+ characters is required)\"}";
        return;
    }
    // A proof can create a row, so it is held to registration's rules: no
    // LAN/loopback multiaddr from outside the box, and the new-row limits.
    // Taking over the exact row that already exists makes nothing new.
    bool exists = _db.nodeExists(peerId);
    if (!exists && refusedAddress(peerId, localRequest)) {
        outStatus = 400;
        outBody = "{\"ok\":false,\"error\":\"that address is on a private network - register the node's public address\"}";
        return;
    }
    std::string id = PeerIdent::extractPeerId(peerId);
    std::string secretHash = sha256Hex(secret);
    // The nonce was issued to the secret that registered (the OLD one when the
    // node is moving to a new secret), so look under both. It is only used up
    // once kubo gives a verdict on the signature: a pool-side failure (its own
    // IPFS down) leaves it for the node to try again.
    std::string nonceKey;
    {
        int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count();
        std::lock_guard<std::mutex> lk(_identityMutex);
        for (const std::string& s: {secret, oldSecret}) {
            if (s.empty()) continue;
            std::string k = id + "|" + sha256Hex(s);
            auto it = _identityNonces.find(k);
            if (it != _identityNonces.end() && now - it->second.issuedAt <= NONCE_LIFE_SECONDS &&
                PeerIdent::constTimeEquals(it->second.nonce, nonce)) {
                nonceKey = k;
                break;
            }
        }
        if (nonceKey.empty()) {
            outBody = "{\"ok\":false,\"error\":\"unknown or expired nonce - it comes with the keepalive reply\"}";
            return;
        }
    }
    std::string reply;
    try {
        reply = CurlHandler::postFile(_identityApi + "key/verify?key=" + id + "&signature=" + signature + "&ipns-base=b58mh",
                                      "file", "message", PeerIdent::identityMessage(nonce, secretHash), 15000);
    } catch (const std::exception& e) {
        outStatus = 503;
        outBody = "{\"ok\":false,\"error\":\"the pool could not reach its own IPFS to check the signature\"}";
        PoolLog::line(std::string("WARNING: identity check for ") + id + " failed: pool IPFS unreachable (" + e.what() + ")");
        return;
    }
    if (reply.find("\"SignatureValid\":") == std::string::npos) {
        // No verdict: kubo answered with an error (an old kubo without
        // key/verify, or a key it couldn't parse). Not the node's fault.
        outStatus = 503;
        outBody = "{\"ok\":false,\"error\":\"the pool's IPFS could not check the signature\"}";
        PoolLog::line("WARNING: identity check for " + id + " got no verdict from the pool's IPFS: " + reply.substr(0, 200));
        return;
    }
    // A verdict: the nonce is spent either way. Whoever removes it first is the
    // one request that may act on it.
    {
        std::lock_guard<std::mutex> lk(_identityMutex);
        auto it = _identityNonces.find(nonceKey);
        if (it == _identityNonces.end() || !PeerIdent::constTimeEquals(it->second.nonce, nonce)) {
            outBody = "{\"ok\":false,\"error\":\"unknown or expired nonce - it comes with the keepalive reply\"}";
            return;
        }
        eraseNonce(it);
    }
    bool valid = reply.find("\"SignatureValid\":true") != std::string::npos &&
                 reply.find("\"Id\":\"" + id + "\"") != std::string::npos;
    if (!valid) {
        outBody = "{\"ok\":false,\"error\":\"signature does not match this IPFS id\"}";
        PoolLog::line("WARNING: identity proof for " + id + " from " + clientIp + " failed - signature does not match");
        return;
    }
    if (!exists && !_db.nodeExists(peerId) && !admitNewRow(clientIp)) {
        outStatus = 429;
        outBody = "{\"ok\":false,\"error\":\"too many new registrations from this address today, or the pool is full\"}";
        return;
    }
    _db.claimIdentity(peerId, address, secret, oldSecret, clientIp);
    PoolLog::line("INFO: node " + id + " proved its IPFS identity" + (oldSecret.empty() ? "" : " and moved to a new secret"));
    outStatus = 200;
    outBody = "{\"ok\":true,\"proven\":true}";
}

// The node's open challenge, or a new one: a byte range of a file the plan
// assigns it, else of any measured file. "" when challenges are off or no file
// has a measured size yet.
std::string PoolServer::challengeFor(const std::string& peerId) {
    if (_challengeIpfsApi.empty()) return "";
    PoolDatabase::Challenge c;
    if (!_db.getOpenChallenge(peerId, c)) {
        auto cids = _db.getPlanCidsCached();
        auto paid = StoragePlan::paidSet(_db.getPlanNodesCached(), _plan);
        std::vector<const StoragePlan::Cid*> assigned, any;
        for (const auto& x: cids) {
            if (x.sizeBytes <= 0 || !KuboClient::safeCid(x.cid)) continue;
            any.push_back(&x);
            if (StoragePlan::isAssigned(x.cid, peerId, paid, _plan.replicas)) assigned.push_back(&x);
        }
        const auto& pool = assigned.empty() ? any : assigned;
        if (pool.empty()) return "";
        std::random_device rd;
        std::mt19937_64 rng(((uint64_t) rd() << 32) ^ rd());
        const StoragePlan::Cid* pick = pool[rng() % pool.size()];
        auto range = StoragePlan::challengeRange(pick->sizeBytes, rng());
        char id[33];
        snprintf(id, sizeof(id), "%016llx%016llx", (unsigned long long) rng(), (unsigned long long) rng());
        c.id = id;
        c.peerId = peerId;
        c.cid = pick->cid;
        c.offset = range.offset;
        c.length = range.length;
        c.issuedAt = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
        _db.insertChallenge(c);
    }
    return "{\"id\":\"" + jsonEscape(c.id) + "\",\"cid\":\"" + jsonEscape(c.cid) +
           "\",\"offset\":" + std::to_string(c.offset) + ",\"length\":" + std::to_string(c.length) +
           ",\"deadline\":" + std::to_string(StoragePlan::CHALLENGE_DEADLINE_SECONDS) + "}";
}

// POST /proof: a node's answer to its challenge, form-encoded
//   peerId=...&secret=...&id=<challenge id>&sha256=<hex of the byte range>
// The answer is judged against the pool's own copy of the range. A challenge
// is answered once; a wrong or late answer lowers the node's proof score, and
// a pool that cannot read the file itself scores nothing either way.
void PoolServer::handleProof(const std::string& body, int& outStatus, std::string& outBody) {
    auto form = parseFormBody(body);
    std::string peerId = form.count("peerId") ? form["peerId"] : "";
    std::string secret = form.count("secret") ? form["secret"] : "";
    std::string id = form.count("id") ? form["id"] : "";
    std::string answer = form.count("sha256") ? form["sha256"] : "";
    if (_challengeIpfsApi.empty()) {
        outStatus = 404;
        outBody = "{\"error\":\"storage challenges are off on this pool\"}";
        return;
    }
    if (peerId.empty() || id.empty() || !_db.nodeSecretMatches(peerId, secret)) {
        outStatus = 403;
        outBody = "{\"error\":\"unknown node or wrong secret\"}";
        return;
    }
    PoolDatabase::Challenge c;
    if (!_db.claimChallenge(id, peerId, c)) {
        outStatus = 409;
        outBody = "{\"error\":\"no open challenge with that id (already answered, expired, or not yours)\"}";
        return;
    }
    std::string bytes;
    if (!KuboClient::catRange(_challengeIpfsApi, c.cid, c.offset, c.length, bytes)) {
        // The pool cannot read its own copy, so it cannot judge. Neither a
        // pass nor a fail: the node is not punished for the pool's gap.
        outStatus = 200;
        outBody = "{\"ok\":true,\"passed\":null,\"reason\":\"the pool could not read that file itself\"}";
        return;
    }
    SHA256 h;
    h.update(bytes);
    bool passed = StoragePlan::sameHash(SHA256::toString(h.digest()), answer);
    _db.recordProofResult(c.id, peerId, passed);
    outStatus = 200;
    outBody = std::string("{\"ok\":true,\"passed\":") + (passed ? "true" : "false") + "}";
}

// Handle the mctrivia-protocol /list registration call: pull peerId + payout
// from the JSON body and upsert the node (with clientIp). Replies with an
// empty changes block plus payoutsEnabled/phase flags so new-format clients
// can show the pool's payout status while legacy clients still see a 200 OK.
void PoolServer::handleList(const std::string& path, const std::string& body, const std::string& clientIp, bool localRequest,
                            int& outStatus, std::string& outBody) {
    // Body is JSON: {"height":N,"version":V,"show":bool,"peerId":"...","payout":"..."}
    std::string peerId = jsonField(body, "peerId");
    std::string payout = jsonField(body, "payout");
    std::string secret = jsonField(body, "secret");
    if (!peerId.empty() && !payout.empty()) {
        try {
            registerNode(peerId, payout, secret, clientIp, localRequest);
        } catch (...) {}
    }

    // We don't track an actual height-delta-based work list yet; Phase 1
    // returns an empty changes block. The client's job is to fetch
    // /permanent/<page>.json for the real list; /list is primarily used for
    // payout registration on the mctrivia protocol side.
    //
    // The key field here is `payoutsEnabled`. New-format clients parse this
    // and display "registered (no payouts yet)" instead of "active" when
    // false. Legacy clients ignore the extra field and still see a 200 OK,
    // which means their registration was accepted even if no money flows.
    //
    // `phase` is informational — operators bump it when they enable payouts
    // (Phase 3) so clients have a clean indicator of the pool's maturity.
    (void) path;
    outStatus = 200;
    outBody = std::string("{\"payoutsEnabled\":") +
              (_payoutsEnabled.load() ? "true" : "false") +
              ",\"phase\":" +
              (_payoutsEnabled.load() ? "3" : "1") +
              ",\"changes\":{}}";
}

void PoolServer::handleNodes(std::string& outBody) {
    outBody = _db.buildNodesJson();
}

void PoolServer::handleMap(std::string& outBody) {
    outBody = _db.buildMapJson();
}

void PoolServer::handleBad(std::string& outBody) {
    // Empty bad list for now. Operator can later add entries if we find
    // assets that need to be explicitly rejected.
    outBody = "{\"assets\":[],\"cids\":[]}";
}
