/*
** WinHTTP-based curl implementation for Windows
** Implements the curl API subset used by DigiAsset Core
** Persists WinHTTP session and connection handles across calls to eliminate
** per-request TCP handshake overhead.
*/
#include "curl/curl.h"
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>
#include <winhttp.h>

// ---- Shutdown abort ------------------------------------------------------------
// The progress-callback abort below is only polled between body chunks, so a request
// blocked waiting for its response - an IPFS pin/add for content nobody serves sends
// nothing for up to 20 minutes - could not be cut short, and node shutdown waited for
// every such pin to time out. curl_stub_abort_all() closes every in-flight request
// handle instead: closing a WinHTTP request handle from another thread cancels the
// blocked call. Requests are tracked by a per-request id, not the handle value, so a
// handle value Windows reuses for a new request can never be closed by mistake.
namespace {
    std::mutex g_inflightMutex;
    std::map<unsigned long long, HINTERNET> g_inflight;
    unsigned long long g_nextRequestId = 1;
    std::atomic<bool> g_abortAll{false};

    // Register an open request; 0 = an abort is in force (caller closes it and bails).
    unsigned long long trackRequest(HINTERNET hRequest) {
        std::lock_guard<std::mutex> lock(g_inflightMutex);
        if (g_abortAll) return 0;
        unsigned long long id = g_nextRequestId++;
        g_inflight[id] = hRequest;
        return id;
    }
    // True if an abort has already closed this request's handle.
    bool requestCancelled(unsigned long long id) {
        std::lock_guard<std::mutex> lock(g_inflightMutex);
        return g_inflight.find(id) == g_inflight.end();
    }
    // Close the request's handle - unless the aborter already did.
    void releaseRequest(unsigned long long id) {
        HINTERNET h = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_inflightMutex);
            auto it = g_inflight.find(id);
            if (it == g_inflight.end()) return;
            h = it->second;
            g_inflight.erase(it);
        }
        WinHttpCloseHandle(h);
    }
} // namespace

void curl_stub_abort_all(int abort) {
    std::map<unsigned long long, HINTERNET> victims;
    {
        std::lock_guard<std::mutex> lock(g_inflightMutex);
        g_abortAll = (abort != 0);
        if (!g_abortAll) return;
        victims.swap(g_inflight);
    }
    for (auto& v: victims) WinHttpCloseHandle(v.second);
}

#pragma comment(lib, "winhttp.lib")

// ---- Helpers ----------------------------------------------------------------

// Convert a UTF-8 std::string to a UTF-16 std::wstring for the wide WinHTTP API.
// Trims the trailing NUL that MultiByteToWideChar appends for the -1 length.
static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring result(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &result[0], len);
    if (!result.empty() && result.back() == L'\0') result.pop_back();
    return result;
}

// Standard Base64 encode — used to build the "Authorization: Basic" header
// value from the user:password embedded in the RPC URL.
static std::string base64Encode(const std::string& in) {
    static const char* chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(chars[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(chars[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

// Decomposed request URL, filled by parseUrl and consumed by the WinHTTP calls.
struct ParsedUrl {
    std::wstring host;
    int port = 80;
    std::wstring path;
    bool isHttps = false;
    std::string username;
    std::string password;
};

// Parse scheme://[user:pass@]host[:port][/path] into the ParsedUrl fields.
// Defaults port to 443 for https and 80 for http, and path to "/".
// Returns false if the URL has no "://" scheme separator.
static bool parseUrl(const std::string& url, ParsedUrl& out) {
    // scheme://[user:pass@]host[:port][/path]
    size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return false;
    std::string scheme = url.substr(0, schemeEnd);
    out.isHttps = (scheme == "https");
    out.port    = out.isHttps ? 443 : 80;

    size_t rest = schemeEnd + 3;

    // user:pass@
    size_t atPos = url.find('@', rest);
    if (atPos != std::string::npos) {
        std::string auth = url.substr(rest, atPos - rest);
        size_t colon = auth.find(':');
        if (colon != std::string::npos) {
            out.username = auth.substr(0, colon);
            out.password = auth.substr(colon + 1);
        } else {
            out.username = auth;
        }
        rest = atPos + 1;
    }

    // host[:port][/path]
    size_t pathStart = url.find('/', rest);
    std::string hostPort;
    std::string path;
    if (pathStart != std::string::npos) {
        hostPort = url.substr(rest, pathStart - rest);
        path     = url.substr(pathStart);
    } else {
        hostPort = url.substr(rest);
        path     = "/";
    }
    // Handle a bracketed IPv6 literal ("[::1]:14022") - its address contains
    // colons, so a naive find(':') would mis-split it - then an optional numeric
    // port. A non-numeric/out-of-range port keeps the scheme default instead of
    // throwing out of parseUrl (which had no caller try/catch, so std::stoi's
    // exception surfaced as an unexpected throw on the RPC/HTTP thread).
    if (!hostPort.empty() && hostPort[0] == '[') {
        size_t close = hostPort.find(']');
        if (close == std::string::npos) return false; // malformed IPv6 literal
        out.host = utf8ToWide(hostPort.substr(1, close - 1));
        size_t pcolon = hostPort.find(':', close);
        if (pcolon != std::string::npos) {
            try { out.port = std::stoi(hostPort.substr(pcolon + 1)); } catch (...) { /* keep default */ }
        }
    } else {
        size_t colon = hostPort.find(':');
        if (colon != std::string::npos) {
            out.host = utf8ToWide(hostPort.substr(0, colon));
            try { out.port = std::stoi(hostPort.substr(colon + 1)); } catch (...) { /* keep default */ }
        } else {
            out.host = utf8ToWide(hostPort);
        }
    }
    out.path = utf8ToWide(path);
    return true;
}

// ---- Handle -----------------------------------------------------------------

// Backing object for a CURL* easy handle. Holds the per-request options set via
// curl_easy_setopt plus the persistent WinHTTP session/connection handles that
// are kept alive across curl_easy_perform calls for keep-alive reuse.
// Progress/abort callback type (CURLOPT_XFERINFOFUNCTION). A typedef is required
// so it can be passed to va_arg() - an inline function-pointer type with commas
// breaks the macro.
typedef int (*XferInfoFn)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t);

struct CurlHandle {
    std::string            url;
    std::string            postFields;
    curl_slist*            headers       = nullptr;
    curl_write_callback    writeFunc     = nullptr;
    void*                  writeData     = nullptr;
    long                   timeoutMs     = 30000;
    // Connect-phase timeout in ms (CURLOPT_CONNECTTIMEOUT, given in seconds). Applied to
    // WinHttpSetTimeouts resolve+connect so an unreachable host fails fast instead of
    // holding the calling thread for the whole request timeout.
    long                   connectTimeoutMs = 10000;
    bool                   isPost        = false;
    long                   responseCode  = 0;

    // Multipart (postFile) body built from curl_mime_* — PR26
    std::string            mimeBody;
    std::string            mimeContentType;
    bool                   hasMime       = false;

    // Progress/abort callback (CURLOPT_XFERINFOFUNCTION). Polled during the body
    // read so abortAllTransfers() can cut a streaming transfer short on shutdown
    // instead of it being a no-op. int(*)(clientp, dltotal, dlnow, ultotal, ulnow),
    // nonzero return = abort.
    XferInfoFn             xferInfoFunc  = nullptr;
    void*                  xferInfoData  = nullptr;
    bool                   noProgress    = true;

    // Persistent WinHTTP handles — reused across curl_easy_perform calls
    HINTERNET              hSession      = nullptr;
    HINTERNET              hConnect      = nullptr;
    // Track what host/port/scheme the connection handle is for
    std::wstring           connHost;
    int                    connPort      = 0;
    bool                   connHttps     = false;
};

// ---- Internal helpers -------------------------------------------------------

// Close and clear the cached WinHTTP connection handle and its host/port/scheme
// tracking, forcing the next request to reconnect. Leaves the session intact.
static void closeConnectHandle(CurlHandle* h) {
    if (h->hConnect) {
        WinHttpCloseHandle(h->hConnect);
        h->hConnect  = nullptr;
        h->connHost  = L"";
        h->connPort  = 0;
        h->connHttps = false;
    }
}

// Open or reuse the WinHTTP session; apply timeout settings.
static CURLcode ensureSession(CurlHandle* h, DWORD timeout) {
    if (!h->hSession) {
        h->hSession = WinHttpOpen(
            L"DigiAssetWindows/1.0",
            WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!h->hSession) return CURLE_FAILED_INIT;

        // Disable automatic Windows auth (NTLM/Negotiate) — prevents hang on HTTP 401
        DWORD autologonPolicy = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
        WinHttpSetOption(h->hSession, WINHTTP_OPTION_AUTOLOGON_POLICY,
                         &autologonPolicy, sizeof(autologonPolicy));

        // Enable modern TLS. WinHTTP otherwise uses the OS-DEFAULT secure
        // protocols, which on many Windows configs is still TLS 1.0/1.1 only. A
        // request to a TLS-1.2+-only server (e.g. the pool behind Caddy) then
        // fails the handshake and the whole call throws - surfacing as "Pool
        // unreachable" even though a browser (its own TLS stack) reaches the site
        // fine, and the node's other calls work because they're plain http. Opt
        // into TLS 1.2 (+1.3 where the SDK/OS supports it); we deliberately do NOT
        // enable the deprecated TLS 1.0/1.1.
        DWORD secureProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
                              | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#endif
                ;
        WinHttpSetOption(h->hSession, WINHTTP_OPTION_SECURE_PROTOCOLS,
                         &secureProtocols, sizeof(secureProtocols));

        // Never follow redirects, as real libcurl does unless CURLOPT_FOLLOWLOCATION is set (and
        // nothing here sets it). WinHTTP's default follows them, and re-sends a POST body on a
        // 307/308 - so an http:// pool, or anyone in the middle of that connection, could bounce
        // the node's keepalive (pool secret and all) to any address, including the local IPFS
        // admin API on 127.0.0.1:5001, which has no authentication.
        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(h->hSession, WINHTTP_OPTION_REDIRECT_POLICY,
                         &redirectPolicy, sizeof(redirectPolicy));
    }
    // Always refresh timeouts in case they changed via CURLOPT_TIMEOUT.
    // Args are (resolve, connect, send, receive). The first two now come from
    // CURLOPT_CONNECTTIMEOUT so an unreachable host fails in ~10s instead of holding the
    // calling thread for the whole request timeout - which for a pin is 20 minutes.
    DWORD connectTimeout = (h->connectTimeoutMs > 0) ? (DWORD) h->connectTimeoutMs : 10000;
    WinHttpSetTimeouts(h->hSession, connectTimeout, connectTimeout, timeout, timeout);
    return CURLE_OK;
}

// Open or reuse the WinHTTP connection handle for this host/port/scheme.
static CURLcode ensureConnect(CurlHandle* h, const ParsedUrl& parsed) {
    bool same = (h->hConnect != nullptr &&
                 h->connHost  == parsed.host &&
                 h->connPort  == parsed.port &&
                 h->connHttps == parsed.isHttps);
    if (same) return CURLE_OK;

    closeConnectHandle(h);
    h->hConnect = WinHttpConnect(h->hSession, parsed.host.c_str(),
                                  (INTERNET_PORT)parsed.port, 0);
    if (!h->hConnect) return CURLE_COULDNT_CONNECT;
    h->connHost  = parsed.host;
    h->connPort  = parsed.port;
    h->connHttps = parsed.isHttps;
    return CURLE_OK;
}

// ---- Public API -------------------------------------------------------------

// Allocate a new easy handle; the CURL* is an opaque pointer to a CurlHandle.
CURL* curl_easy_init(void) {
    return reinterpret_cast<CURL*>(new CurlHandle());
}

void curl_easy_reset(CURL* handle) {
    CurlHandle* h = reinterpret_cast<CurlHandle*>(handle);
    if (!h) return;
    // Reset per-request state but preserve persistent WinHTTP session/connection
    h->url.clear();
    h->postFields.clear();
    h->headers       = nullptr;
    h->writeFunc     = nullptr;
    h->writeData     = nullptr;
    h->timeoutMs     = 30000;
    h->connectTimeoutMs = 10000;
    h->isPost        = false;
    h->responseCode  = 0;
    // Clear multipart state too — otherwise a handle reused after a postFile()
    // keeps hasMime=true and the stale mimeBody, so the next plain GET/POST would
    // wrongly resend the old multipart/form-data body. (L7)
    h->mimeBody.clear();
    h->mimeContentType.clear();
    h->hasMime       = false;
    // Progress/abort callback is per-request too (re-applied via applyAbortCheck).
    h->xferInfoFunc  = nullptr;
    h->xferInfoData  = nullptr;
    h->noProgress    = true;
    // hSession, hConnect, connHost, connPort, connHttps are preserved
}

// Set one request option (URL, POST fields, headers, timeout, write callback,
// etc.) via the variadic curl API. Unrecognized options are accepted and their
// argument consumed as a no-op. Always returns CURLE_OK.
// Build a multipart/form-data body from a curl_mime and store it on the handle
// (defined at the bottom of this file, after the curl_mime struct). PR26.
static void buildMultipartBody(CurlHandle* h, curl_mime* mime);

CURLcode curl_easy_setopt(CURL* handle, CURLoption option, ...) {
    CurlHandle* h = reinterpret_cast<CurlHandle*>(handle);
    if (!h) return CURLE_BAD_FUNCTION_ARGUMENT;

    va_list args;
    va_start(args, option);

    switch (option) {
        case CURLOPT_URL:
            h->url = va_arg(args, const char*);
            break;
        case CURLOPT_WRITEFUNCTION:
            h->writeFunc = va_arg(args, curl_write_callback);
            break;
        case CURLOPT_WRITEDATA:
            h->writeData = va_arg(args, void*);
            break;
        case CURLOPT_POSTFIELDS:
            h->postFields = va_arg(args, const char*);
            h->isPost = true;
            break;
        case CURLOPT_HTTPHEADER:
            h->headers = va_arg(args, curl_slist*);
            break;
        case CURLOPT_TIMEOUT_MS:
            h->timeoutMs = va_arg(args, long);
            break;
        case CURLOPT_CONNECTTIMEOUT:
            h->connectTimeoutMs = va_arg(args, long) * 1000L;   //libcurl takes seconds
            break;
        case CURLOPT_TIMEOUT:
            h->timeoutMs = va_arg(args, long) * 1000L;
            break;
        case CURLOPT_POST:
            h->isPost = (va_arg(args, long) != 0);
            break;
        case CURLOPT_MIMEPOST: {
            curl_mime* mime = va_arg(args, curl_mime*);
            if (mime) buildMultipartBody(h, mime); // sets mimeBody/mimeContentType/hasMime/isPost
            break;
        }
        case CURLOPT_XFERINFOFUNCTION:
            h->xferInfoFunc = va_arg(args, XferInfoFn);
            break;
        case CURLOPT_XFERINFODATA:
            h->xferInfoData = va_arg(args, void*);
            break;
        case CURLOPT_NOPROGRESS:
            h->noProgress = (va_arg(args, long) != 0);
            break;
        default:
            // consume unknown argument (treat as long/pointer) - harmless no-op.
            (void)va_arg(args, void*);
            break;
    }

    va_end(args);
    return CURLE_OK;
}

// Execute the configured HTTP(S) request synchronously over WinHTTP.
// Parses the URL, (re)opens the persistent session and connection, builds the
// header block (extra headers, Basic auth, default Content-Type for POST),
// sends the request with one automatic reconnect retry for stale keep-alive
// connections, records the HTTP status code, and streams the response body to
// the registered write callback. Returns a CURLcode mapping the WinHTTP result.
CURLcode curl_easy_perform(CURL* easy_handle) {
    CurlHandle* h = reinterpret_cast<CurlHandle*>(easy_handle);
    if (!h || h->url.empty()) return CURLE_URL_MALFORMAT;

    ParsedUrl parsed;
    if (!parseUrl(h->url, parsed)) return CURLE_URL_MALFORMAT;

    DWORD timeout = (h->timeoutMs > 0) ? (DWORD)h->timeoutMs : 30000;

    // CURLOPT_TIMEOUT_MS limits the WHOLE transfer in libcurl, but WinHTTP's timeouts are
    // per operation: each receive gets the full allowance again, so a server that trickles
    // a few bytes every so often never trips them and holds the calling thread forever.
    // Track the overall deadline here, and before each blocking receive shrink the
    // request's receive timeout to whatever is left of it.
    const ULONGLONG deadline = GetTickCount64() + timeout;
    auto remainingMs = [deadline]() -> DWORD {
        ULONGLONG now = GetTickCount64();
        return (now >= deadline) ? 0 : (DWORD)(deadline - now);
    };
    auto limitReceive = [](HINTERNET hRequest, DWORD ms) {
        WinHttpSetOption(hRequest, WINHTTP_OPTION_RECEIVE_TIMEOUT, &ms, sizeof(ms));
        WinHttpSetOption(hRequest, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &ms, sizeof(ms));
    };

    // Ensure we have a persistent session handle
    CURLcode rc = ensureSession(h, timeout);
    if (rc != CURLE_OK) return rc;

    // Ensure we have a connection handle for this host/port/scheme
    rc = ensureConnect(h, parsed);
    if (rc != CURLE_OK) return rc;

    // Build extra headers string
    std::wstring extraHeaders;
    for (curl_slist* sl = h->headers; sl; sl = sl->next) {
        extraHeaders += utf8ToWide(sl->data);
        extraHeaders += L"\r\n";
    }
    if (!parsed.username.empty()) {
        std::string encoded = base64Encode(parsed.username + ":" + parsed.password);
        extraHeaders += L"Authorization: Basic ";
        extraHeaders += utf8ToWide(encoded);
        extraHeaders += L"\r\n";
    }
    // libcurl automatically sets Content-Type for POSTFIELDS — match that behavior.
    // Without this, servers like Express body-parser silently drop the body.
    if (h->isPost && (!h->postFields.empty() || h->hasMime)) {
        // Only add if user hasn't already provided one
        bool hasContentType = false;
        for (curl_slist* sl = h->headers; sl; sl = sl->next) {
            std::string hdr(sl->data);
            std::string lower;
            for (char c : hdr) lower += (char)tolower(c);
            if (lower.find("content-type:") == 0) { hasContentType = true; break; }
        }
        if (!hasContentType) {
            if (h->hasMime) {
                extraHeaders += L"Content-Type: " + utf8ToWide(h->mimeContentType) + L"\r\n";
            } else {
                extraHeaders += L"Content-Type: application/x-www-form-urlencoded\r\n";
            }
        }
    }

    // A multipart (postFile) body takes precedence over plain postFields.
    const std::string& reqBody = h->hasMime ? h->mimeBody : h->postFields;
    const void* postData    = h->isPost ? reqBody.data()        : nullptr;
    DWORD       postDataLen = h->isPost ? (DWORD)reqBody.size()  : 0;

    // Attempt the request, with one reconnect retry if the connection was stale
    for (int attempt = 0; attempt < 2; ++attempt) {
        DWORD reqFlags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        const wchar_t* method = h->isPost ? L"POST" : L"GET";
        HINTERNET hRequest = WinHttpOpenRequest(
            h->hConnect,
            method,
            parsed.path.c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            reqFlags);

        if (!hRequest) {
            // Connection handle is bad — drop it and reconnect
            closeConnectHandle(h);
            if (ensureConnect(h, parsed) != CURLE_OK) return CURLE_COULDNT_CONNECT;
            continue; // retry with fresh connection
        }
        // Registered so curl_stub_abort_all() can cancel it while it is blocked.
        const unsigned long long reqId = trackRequest(hRequest);
        if (reqId == 0) {
            WinHttpCloseHandle(hRequest);
            return CURLE_ABORTED_BY_CALLBACK; // shutting down: start nothing new
        }

        BOOL sent;
        if (!extraHeaders.empty()) {
            sent = WinHttpSendRequest(
                hRequest,
                extraHeaders.c_str(), (DWORD)extraHeaders.size(),
                (LPVOID)postData, postDataLen, postDataLen,
                0);
        } else {
            sent = WinHttpSendRequest(
                hRequest,
                WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                (LPVOID)postData, postDataLen, postDataLen,
                0);
        }

        if (!sent) {
            DWORD err = GetLastError();
            bool cancelled = requestCancelled(reqId);
            releaseRequest(reqId);
            if (cancelled) return CURLE_ABORTED_BY_CALLBACK;
            if (attempt == 0 && err != ERROR_WINHTTP_TIMEOUT && !h->isPost) {
                // Possibly stale keep-alive connection — reconnect and retry once.
                // GET ONLY: never silently re-send a POST. The Core JSON-RPC path
                // carries money-moving calls (sendtoaddress/send); if the original
                // POST actually reached the wallet before the connection errored, a
                // blind retry could double-spend. A POST on a dead keep-alive
                // connection instead fails cleanly as "not sent" and the caller
                // decides whether to retry (GETs are idempotent, so they still do).
                closeConnectHandle(h);
                if (ensureConnect(h, parsed) != CURLE_OK) return CURLE_COULDNT_CONNECT;
                continue;
            }
            if (err == ERROR_WINHTTP_TIMEOUT)           return CURLE_OPERATION_TIMEDOUT;
            if (err == ERROR_WINHTTP_NAME_NOT_RESOLVED) return CURLE_COULDNT_RESOLVE_HOST;   //DNS - not the server's fault
            if (err == ERROR_WINHTTP_CANNOT_CONNECT ||
                err == ERROR_WINHTTP_CONNECTION_ERROR)  return CURLE_COULDNT_CONNECT;
            return CURLE_SEND_ERROR;
        }

        // 0 would mean "no timeout" to WinHTTP, so an exhausted budget ends here instead
        DWORD left = remainingMs();
        if (left == 0) {
            releaseRequest(reqId);
            return CURLE_OPERATION_TIMEDOUT;
        }
        limitReceive(hRequest, left);
        if (!WinHttpReceiveResponse(hRequest, nullptr)) {
            DWORD err = GetLastError();
            bool cancelled = requestCancelled(reqId);
            releaseRequest(reqId);
            if (cancelled) return CURLE_ABORTED_BY_CALLBACK;
            return ((err == ERROR_WINHTTP_TIMEOUT) || (remainingMs() == 0)) ? CURLE_OPERATION_TIMEDOUT : CURLE_RECV_ERROR;
        }

        // HTTP status code
        DWORD statusCode = 0;
        DWORD sz = sizeof(statusCode);
        WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode, &sz,
            WINHTTP_NO_HEADER_INDEX);
        h->responseCode = (long)statusCode;

        // Read body via write callback. Distinguish a CLEAN end of body from a
        // dropped connection / read error: WinHttpQueryDataAvailable returning
        // FALSE (or WinHttpReadData failing) mid-stream means the transfer was cut
        // short, which must be reported as an error - NOT CURLE_OK. Otherwise a
        // truncated download (e.g. a partially-received IPFS file) is written to
        // disk and reported as complete, and callers that don't verify content
        // (IPFS cat-to-file) silently accept corrupt/short data. Real libcurl
        // returns CURLE_PARTIAL_FILE here.
        CURLcode result = CURLE_OK;
        if (h->writeFunc) {
            std::vector<char> buf(65536);
            for (;;) {
                // Cooperative abort (used by IPFS::stop()/abortAllTransfers on
                // shutdown): if the progress callback says stop, end the transfer
                // now instead of streaming the whole body. Note this checks between
                // chunks, so it cuts a streaming download short promptly; a request
                // blocked with no data still ends via the WinHTTP receive timeout.
                if (h->xferInfoFunc && !h->noProgress &&
                    h->xferInfoFunc(h->xferInfoData, 0, 0, 0, 0) != 0) {
                    result = CURLE_ABORTED_BY_CALLBACK;
                    break;
                }
                // whole-transfer deadline (see the top of this function)
                DWORD bodyLeft = remainingMs();
                if (bodyLeft == 0) {
                    result = CURLE_OPERATION_TIMEDOUT;
                    break;
                }
                limitReceive(hRequest, bodyLeft);
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(hRequest, &available)) {
                    // connection dropped before body finished - or an abort closed it, or
                    // the deadline ran out while waiting for the next chunk
                    DWORD err = GetLastError();
                    if (requestCancelled(reqId)) result = CURLE_ABORTED_BY_CALLBACK;
                    else if ((err == ERROR_WINHTTP_TIMEOUT) || (remainingMs() == 0)) result = CURLE_OPERATION_TIMEDOUT;
                    else result = CURLE_PARTIAL_FILE;
                    break;
                }
                if (available == 0) break; // clean end of body
                if (available > (DWORD)buf.size()) buf.resize(available);
                DWORD bytesRead = 0;
                if (!WinHttpReadData(hRequest, buf.data(), available, &bytesRead)) {
                    // read failed mid-stream (also avoids a busy spin) - or an abort closed it
                    DWORD err = GetLastError();
                    if (requestCancelled(reqId)) result = CURLE_ABORTED_BY_CALLBACK;
                    else if ((err == ERROR_WINHTTP_TIMEOUT) || (remainingMs() == 0)) result = CURLE_OPERATION_TIMEDOUT;
                    else result = CURLE_RECV_ERROR;
                    break;
                }
                if (bytesRead == 0) break; // no more data
                size_t written = h->writeFunc(buf.data(), 1, bytesRead, h->writeData);
                if (written != bytesRead) { result = CURLE_WRITE_ERROR; break; }
            }
        }

        releaseRequest(reqId);
        return result;
    }

    return CURLE_COULDNT_CONNECT;
}

// Close both WinHTTP handles and free the CurlHandle. Safe on a null handle.
void curl_easy_cleanup(CURL* handle) {
    CurlHandle* h = reinterpret_cast<CurlHandle*>(handle);
    if (!h) return;
    closeConnectHandle(h);
    if (h->hSession) {
        WinHttpCloseHandle(h->hSession);
        h->hSession = nullptr;
    }
    delete h;
}

// Retrieve post-request info; only CURLINFO_RESPONSE_CODE is supported and
// writes the last HTTP status code into the caller's long*. Others are no-ops.
CURLcode curl_easy_getinfo(CURL* handle, CURLINFO info, ...) {
    CurlHandle* h = reinterpret_cast<CurlHandle*>(handle);
    va_list args;
    va_start(args, info);
    if (info == CURLINFO_RESPONSE_CODE) {
        long* code = va_arg(args, long*);
        if (code && h) *code = h->responseCode;
    } else {
        (void)va_arg(args, void*);
    }
    va_end(args);
    return CURLE_OK;
}

// Map a CURLcode to a human-readable static string for logging.
const char* curl_easy_strerror(CURLcode code) {
    switch (code) {
        case CURLE_OK:                  return "No error";
        case CURLE_OPERATION_TIMEDOUT:  return "Operation timed out";
        case CURLE_COULDNT_RESOLVE_HOST: return "Could not resolve host";
        case CURLE_COULDNT_CONNECT:     return "Could not connect to server";
        case CURLE_URL_MALFORMAT:       return "URL malformed";
        case CURLE_SEND_ERROR:          return "Failed to send data";
        case CURLE_RECV_ERROR:          return "Failed to receive data";
        case CURLE_FAILED_INIT:         return "Failed to initialize";
        default:                        return "curl operation error";
    }
}

// Append a copy of `string` as a new node to a curl header list (creating the
// list if null) and return the list head, matching libcurl semantics.
struct curl_slist* curl_slist_append(struct curl_slist* list, const char* string) {
    struct curl_slist* item = new curl_slist();
    item->data = _strdup(string);
    item->next = nullptr;
    if (!list) return item;
    curl_slist* end = list;
    while (end->next) end = end->next;
    end->next = item;
    return list;
}

// Free every node of a curl header list along with its duplicated strings.
void curl_slist_free_all(struct curl_slist* list) {
    while (list) {
        curl_slist* next = list->next;
        free(list->data);
        delete list;
        list = next;
    }
}

CURLcode curl_global_init(long flags) {
    (void)flags;
    return CURLE_OK;
}

void curl_global_cleanup(void) {
}

// --- asset_features (PR26) multipart-upload over WinHTTP --------------------
// Real implementation: curl_mime_* accumulate named/file parts; CURLOPT_MIMEPOST
// (in curl_easy_setopt) calls buildMultipartBody() to render a multipart/form-data
// body, which curl_easy_perform() then POSTs. Mirrors libcurl's mime API closely
// enough for the asset-issuance file-upload path (issueasset with media).
struct curl_mimepart {
    std::string name;
    std::string filename;
    std::string data;
};
struct curl_mime {
    std::vector<curl_mimepart*> parts;
    ~curl_mime() { for (curl_mimepart* p : parts) delete p; }
};

curl_mime* curl_mime_init(CURL*) { return new curl_mime(); }
curl_mimepart* curl_mime_addpart(curl_mime* mime) {
    if (!mime) return nullptr;
    curl_mimepart* p = new curl_mimepart();
    mime->parts.push_back(p);
    return p;
}
CURLcode curl_mime_name(curl_mimepart* part, const char* name) {
    if (part && name) part->name = name;
    return CURLE_OK;
}
CURLcode curl_mime_filename(curl_mimepart* part, const char* filename) {
    if (part && filename) part->filename = filename;
    return CURLE_OK;
}
CURLcode curl_mime_data(curl_mimepart* part, const char* data, size_t datasize) {
    if (part && data) part->data.assign(data, datasize);
    return CURLE_OK;
}
void curl_mime_free(curl_mime* mime) { delete mime; }

// Render all parts into a multipart/form-data body + matching Content-Type and
// mark the handle as a POST. A fixed boundary is used (real libcurl randomizes);
// asset payloads won't contain this token, so it is safe in practice.
static void buildMultipartBody(CurlHandle* h, curl_mime* mime) {
    const std::string boundary = "----DigiAssetWindowsBoundary8f2a1c6b4e07";
    std::string body;
    for (curl_mimepart* p : mime->parts) {
        body += "--" + boundary + "\r\n";
        body += "Content-Disposition: form-data; name=\"" + p->name + "\"";
        if (!p->filename.empty()) body += "; filename=\"" + p->filename + "\"";
        body += "\r\n";
        body += "Content-Type: application/octet-stream\r\n\r\n";
        body.append(p->data);
        body += "\r\n";
    }
    body += "--" + boundary + "--\r\n";
    h->mimeBody        = std::move(body);
    h->mimeContentType = "multipart/form-data; boundary=" + boundary;
    h->hasMime         = true;
    h->isPost          = true;
}
