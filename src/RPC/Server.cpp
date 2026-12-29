//
// Created by mctrivia on 11/09/23.
//
// Server.cpp - Implementation of the node's JSON-RPC/HTTP server (RPC::Server).
//
// Accepts HTTP connections on the configured RPC port, verifies HTTP Basic
// Auth, parses the JSON-RPC request, and dispatches it: cached block-stable
// results are returned immediately, in-process custom methods are invoked from
// the `methods` table, and anything else is forwarded to DigiByte Core. This
// fork deliberately includes individual boost::asio sub-headers to dodge the
// no-op <boost/asio.hpp> stub on the include path (see notes below and in the
// header). See RPC/Server.h for the class overview and error-code constants.

#include "RPC/Server.h"
#include "DSAsset/Api.h"
#include "AcceptWaker.h"
#include "AppMain.h"
#include "Config.h"
#include "DigiByteCore.h"
#include "Log.h"
#include "RPC/MethodList.h"
#include "Version.h"
#include "utils.h"
#include <algorithm>
#include <cctype>
#include <set>
// Include specific boost::asio sub-headers rather than <boost/asio.hpp>.
// src/boost/asio.hpp is a no-op stub on this fork's include path — including
// the top-level header gets the stub, which silently breaks all socket ops.
// Including individual sub-headers bypasses the stub because the stub only
// shadows <boost/asio.hpp>, not <boost/asio/*.hpp>. Also need the real boost
// include path added via compile_flags in CMakeLists.txt.
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <iostream>
#include <sstream>
#include <jsonrpccpp/client.h>
#include <jsonrpccpp/client/connectors/httpclient.h>
#include <memory>
#include <chrono>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <poll.h>
#endif



using namespace std;

namespace RPC {
    namespace {
        ///List of RPC commands whose values will not change until a new block is added
        vector<string> cacheableRpcCommands = {
                "getbestblockhash",
                "getblock",
                "getblockchaininfo",
                "getblockcount",
                "getblockfilter",
                "getblockhash",
                "getblockheader",
                "getblockstats",
                "getchaintips",
                "getchaintxstats",
                "getdifficulty",
                "getmempoolancestors",
                "getmempooldescendants",
                "getmempoolentry",
                "getmempoolinfo",
                "getrawmempool",
                "gettxout",
                "gettxoutproof",
                "gettxoutsetinfo",
                "preciousblock",
                "pruneblockchain",
                "savemempool",
                "scantxoutset",
                "verifychain",
                "verifytxoutproof"};

        // Simple Base64 decoder for Basic Auth when OpenSSL is unavailable
        static std::string base64Decode(const std::string& input) {
            static const std::string charset = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string decoded;
            int val = 0;
            int valb = -8;
            for (unsigned char c : input) {
                if (isspace(c) || c == '=') {
                    if (c == '=') break;
                    continue;
                }
                size_t pos = charset.find(c);
                if (pos == std::string::npos) break;
                val = (val << 6) + static_cast<int>(pos);
                valb += 6;
                if (valb >= 0) {
                    decoded.push_back(char((val >> valb) & 0xFF));
                    valb -= 8;
                }
            }
            return decoded;
        }
    } // namespace

    /**
     * Small class that allows easy forcing close socket when it goes out of scope
     */
    class SocketRAII {
    public:
        explicit SocketRAII(tcp::socket& s) : socket(s) {}
        ~SocketRAII() { socket.close(); }

    private:
        tcp::socket& socket;
    };

    /**
     * Waits until the socket can be read(or written), or throws once the deadline has passed.
     * SO_RCVTIMEO/SO_SNDTIMEO are no substitute: asio's blocking read and write on Linux just
     * wait again when they expire, so a client that sends nothing would still hold the thread.
     */
    static void waitForSocket(tcp::socket& socket, bool forWrite, std::chrono::steady_clock::time_point deadline,
                              const char* whyTimedOut) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) throw DigiByteException(HTTP_BAD_REQUEST, whyTimedOut);
#ifdef _WIN32
        WSAPOLLFD p{};
        p.fd = socket.native_handle();
        p.events = forWrite ? POLLWRNORM : POLLRDNORM;
        int ready = WSAPoll(&p, 1, static_cast<INT>(left));
#else
        pollfd p{};
        p.fd = socket.native_handle();
        p.events = forWrite ? POLLOUT : POLLIN;
        int ready = ::poll(&p, 1, static_cast<int>(left));
#endif
        if (ready <= 0) throw DigiByteException(HTTP_BAD_REQUEST, whyTimedOut);
    }

    /*
    ███████╗███████╗████████╗██╗   ██╗██████╗
    ██╔════╝██╔════╝╚══██╔══╝██║   ██║██╔══██╗
    ███████╗█████╗     ██║   ██║   ██║██████╔╝
    ╚════██║██╔══╝     ██║   ██║   ██║██╔═══╝
    ███████║███████╗   ██║   ╚██████╔╝██║
    ╚══════╝╚══════╝   ╚═╝    ╚═════╝ ╚═╝
     */
    /**
     * Builds the RPC server from a config file. Reads rpcuser/rpcpassword,
     * rpcassetport (default 14024), rpcthreads (default 16), the rpcallow map
     * and rpcdebugshowparamsonerror; opens, binds and listens on the TCP
     * acceptor, then spins up the worker thread pool running _io.run(). Throws
     * (and logs CRITICAL) if any step fails. Does NOT begin accepting
     * connections — call start() for that. See the inline notes re:
     * _workGuard/_acceptor being members to keep the io_context alive and avoid
     * the boost::asio stub.
     * @param fileName path to the config file (default "config.cfg")
     */
    Server::Server(const string& fileName, Mode mode)
        : _mode(mode),
          _io(),
          _workGuard(boost::asio::make_work_guard(_io)),
          _acceptor(_io) {
        // _workGuard is a MEMBER now, not a local. Previously this was:
        //     auto work = boost::asio::make_work_guard(_io);
        // inside the ctor body, which meant the work guard was destroyed the
        // moment the ctor returned. With no work guard, _io.run() on every
        // pool thread returned immediately because the queue was empty, the
        // thread pool emptied, and any boost::asio::post() from accept() had
        // no worker threads to run it. Making it a member keeps _io alive
        // for the full lifetime of Server and keeps the pool actually running.
        //
        // _acceptor is also in the init list because real boost::asio's
        // basic_socket_acceptor has no default constructor — the previous
        // stub header at src/boost/asio.hpp did have one (that no-op'd every
        // operation), which is exactly why RPC never actually listened.
        Log* log = Log::GetInstance();

        try {
            Config config = Config(fileName);
            std::string bindAddr;
            if (_mode == Mode::DSAsset) {
                //DSIP-0001 listener: separate credentials that must not reuse the main RPC
                //password, always loopback, no rpcallow map (the method table is fixed)
                _username = config.getString("dsassetuser", "");
                _password = config.getString("dsassetpassword", "");
                if (_username.empty() || (_password.size() < 16) || (_password == config.getString("rpcpassword", ""))) {
                    throw std::runtime_error("dsasset listener needs dsassetuser and a dsassetpassword of at least 16 characters that differs from rpcpassword");
                }
                _port = config.getInteger("dsassetport", 14027);
                bindAddr = "127.0.0.1";
            } else {
                _username = config.getString("rpcuser");
                _password = config.getString("rpcpassword");
                _port = config.getInteger("rpcassetport", 14024);

                // Bind LOOPBACK by default (the documented localhost-only design).
                // This RPC forwards wallet money-movement calls to Core, so it must
                // not be LAN/internet-reachable. rpcassetbind can override; a bad value
                // falls back to 127.0.0.1. (audit MUST-FIX #7)
                //
                // NOT rpcbind: that is DigiByte Core's address, the host this node CONNECTS
                // to (DigiByteCore.cpp). Reading it here meant a node pointed at a Core on
                // another machine tried to listen on that machine's address - failing to
                // start its RPC, or, with a LAN address of this PC, listening on the LAN
                // with Core's own credentials.
                bindAddr = config.getString("rpcassetbind", "127.0.0.1");
            }
            boost::system::error_code bindEc;
            boost::asio::ip::address bindIp = boost::asio::ip::make_address(bindAddr, bindEc);
            if (bindEc) bindIp = boost::asio::ip::make_address("127.0.0.1");
            if (!bindIp.is_loopback()) {
                log->addMessage("RPC server is listening on " + bindIp.to_string() +
                                        " (rpcassetbind), not just this PC. Anyone who can reach it and has the"
                                        " RPC password can move this wallet's funds.",
                                Log::WARNING);
            }
            tcp::endpoint endpoint(bindIp, _port);
            // Play-by-play trace of the acceptor setup. These were INFO while we
            // were diagnosing the boost::asio stub silently no-op'ing socket ops;
            // now demoted to DEBUG so a normal startup isn't noisy. The one
            // human-relevant line ("RPC Server listening on port N") stays below.
            log->addMessage("RPC::Server ctor: opening acceptor on port " + std::to_string(_port), Log::DEBUG);
            _acceptor.open(endpoint.protocol());
            _acceptor.set_option(tcp::acceptor::reuse_address(true));
            _acceptor.bind(endpoint);
            _acceptor.listen();
            log->addMessage("RPC::Server ctor: bound + listening", Log::DEBUG);

            // Ask boost what it thinks the acceptor is bound to. If listen
            // succeeded but the endpoint is bogus or the native socket is
            // invalid, this will disagree with our expectations.
            try {
                auto le = _acceptor.local_endpoint();
                std::ostringstream oss;
                oss << "RPC::Server ctor: local_endpoint = " << le.address().to_string()
                    << ":" << le.port() << " is_open=" << _acceptor.is_open()
                    << " native=" << (long long)_acceptor.native_handle();
                log->addMessage(oss.str(), Log::DEBUG);
            } catch (const std::exception& e) {
                log->addMessage(std::string("RPC::Server ctor: local_endpoint() threw: ") + e.what(), Log::CRITICAL);
            }

            if (_mode == Mode::Main) _allowedRPC = config.getBoolMap("rpcallow");
            _showParamsOnError = (_mode == Mode::Main) && config.getBool("rpcdebugshowparamsonerror", false);

            // Create a pool of threads to run all of the io_services.
            // Adopt upstream (mctrivia/development) ordering: bind/listen the
            // acceptor BEFORE spawning the pool, so a bind failure throws
            // without leaking worker threads. We keep our config key/default
            // (rpcthreads, 16); upstream uses rpcparallel/8.
            size_t poolSize = (_mode == Mode::DSAsset) ? std::max(1, std::min(16, config.getInteger("dsassetthreads", 4)))
                                                       : config.getInteger("rpcthreads", 16);
            for (std::size_t i = 0; i < poolSize; ++i) {
                _thread_pool.emplace_back([this] { run_thread(); });
            }

            log->addMessage(std::string(_mode == Mode::DSAsset ? "dsasset listener (DSIP-0001)" : "RPC Server") +
                            " listening on port " + std::to_string(_port));
        } catch (const std::exception& e) {
            log->addMessage(std::string("RPC::Server ctor exception: ") + e.what(), Log::CRITICAL);
            throw;
        } catch (...) {
            log->addMessage("RPC::Server ctor unknown exception", Log::CRITICAL);
            throw;
        }
    }

    /**
     * Destructor. Joins every worker thread in the pool so the io_context's
     * threads are fully torn down before the object is destroyed.
     */
    Server::~Server() {
        stop();
    }

    /**
     * Worker-thread body: runs the io_context event loop. Blocks in _io.run()
     * processing posted connection-handling work until the io_context is
     * stopped or runs out of work (kept alive by _workGuard).
     */
    void Server::run_thread() {
        _io.run();
    }

    /**
     * Launches the accept loop on this Server's OWN _acceptThread and returns
     * immediately (non-blocking). Owning the thread here — rather than having the
     * caller run start() on a detached thread — is what lets stop() join it
     * deterministically instead of orphaning it. The thread runs accept() until
     * the listening socket dies (natural failure) or stop() closes the acceptor.
     * On a NATURAL death it clears AppMain's RPC pointer so the dashboard reports
     * RPC down; on a stop()-initiated close it does NOT touch that pointer, since
     * shutdown owns the pointer's lifetime and clearing it would race teardown.
     */
    void Server::start() {
        _acceptThread = std::thread([this] {
            Log* log = Log::GetInstance();
            try {
                accept();
            } catch (const std::exception& e) {
                log->addMessage(std::string("RPC server stopped: ") + e.what(), Log::CRITICAL);
            } catch (...) {
                log->addMessage("RPC server stopped with unknown error", Log::CRITICAL);
            }
            // Only report "socket died" when the loop ended on its own. If stop()
            // closed the acceptor we're in a controlled shutdown — leave the
            // AppMain pointer alone so we don't race main's teardown of it.
            if (!_stopRequested) {
                log->addMessage("RPC Server accept loop exited (socket closed)", Log::CRITICAL);
                AppMain::GetInstance()->setRpcServer(nullptr);
            }
        });
    }

    /**
     * Stops accepting connections, drains the worker pool and joins all threads.
     * Safe to call more than once.  After stop() no thread of this Server touches
     * shared state, so the rest of the app can be torn down.
     */
    void Server::stop() {
        if (_stopRequested.exchange(true)) return;
        boost::system::error_code ec;
        //closing the acceptor does NOT unblock a thread already inside accept() - see AcceptWaker.h.
        //This fork previously assumed it did; upstream (4ae175d) showed otherwise.
        wakeBlockedAccept(_acceptor);
        _acceptor.close(ec);
        if (_acceptThread.joinable()) _acceptThread.join();
        _workGuard.reset();
        _io.stop();
        for (auto& thread: _thread_pool) {
            if (thread.joinable()) thread.join();
        }
    }

    /*
     ██████╗ ███████╗███╗   ██╗███████╗██████╗ ██╗ ██████╗
    ██╔════╝ ██╔════╝████╗  ██║██╔════╝██╔══██╗██║██╔════╝
    ██║  ███╗█████╗  ██╔██╗ ██║█████╗  ██████╔╝██║██║
    ██║   ██║██╔══╝  ██║╚██╗██║██╔══╝  ██╔══██╗██║██║
    ╚██████╔╝███████╗██║ ╚████║███████╗██║  ██║██║╚██████╗
     ╚═════╝ ╚══════╝╚═╝  ╚═══╝╚══════╝╚═╝  ╚═╝╚═╝ ╚═════╝
     */

    /**
     * Infinite accept loop. For each incoming connection it assigns a
     * monotonically increasing call number, blocks in _acceptor.accept(), then
     * posts handleConnection() onto the io_context so a pool thread services it
     * while this loop goes back to accepting. Per-connection accept errors are
     * caught and logged at DEBUG so one bad connection never breaks the loop.
     * Marked [[noreturn]] — it only leaves by throwing (propagated to start()).
     */
    void Server::accept() {
        Log* log = Log::GetInstance();
        while (!_stopRequested) {
            uint64_t callNumber = _callCounter++; // Get a unique identifier for this call
            try {
                auto socket = std::make_shared<tcp::socket>(_io);
                _acceptor.accept(*socket);
                //Every accepted connection used to queue for a worker with no limit, so a flood
                //of connections held handles and memory without end.  Past the cap, close at once.
                if (_openConnections.load() >= MAX_OPEN_CONNECTIONS) {
                    boost::system::error_code ignored;
                    socket->close(ignored);
                    continue;
                }
                _openConnections++;
                log->addMessage("RPC call #" + std::to_string(callNumber) + " received", Log::DEBUG);
                boost::asio::post(_io, [this, socket, callNumber]() {
                    struct Release {
                        std::atomic<int>& n;
                        ~Release() { n--; }
                    } release{_openConnections};
                    this->handleConnection(socket, callNumber);
                });
            } catch (const std::exception& e) {
                if (_stopRequested) break; //acceptor closed by stop()
                log->addMessage("Unexpected exception in RPC call #" + std::to_string(callNumber) + ": " + e.what(), Log::DEBUG);
                //e.g. out of handles: without a pause this loop spun at 100% CPU
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            } catch (...) {
                if (_stopRequested) break;
                log->addMessage("Unknown exception in RPC call #" + std::to_string(callNumber), Log::DEBUG);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    /**
     * Services a single accepted connection end-to-end on a pool thread: parses
     * the request, dispatches it via handleRpcRequest(), and writes back either
     * the result or a JSON-RPC error response, then closes the socket (via
     * SocketRAII). Silently drops liveness-probe/empty connections (the "empty"
     * DigiByteException) without replying. Optionally logs request params on
     * error when rpcdebugshowparamsonerror is set, and always logs the call's
     * duration in microseconds at DEBUG.
     * @param socket shared socket for this connection (closed on return)
     * @param callNumber sequence id used only for correlating log lines
     */
    void Server::handleConnection(std::shared_ptr<tcp::socket> socket, uint64_t callNumber) {
        Log* log = Log::GetInstance();

        std::chrono::steady_clock::time_point startTime;
        string method = "NA";
        try {
            //get the socket
            SocketRAII socketGuard(*socket); //make sure socket always gets closed

            //start timer and add debug log
            log->addMessage("RPC call #" + std::to_string(callNumber) + " started", Log::DEBUG);
            startTime = std::chrono::steady_clock::now();

            // Handle the request and send the response
            Value response;
            Value request;
            bool error = false;
            try {
                request = parseRequest(*socket);
                if (_mode == Mode::DSAsset) {
                    response = handleDSAssetRequest(request);
                } else {
                    method = request["method"].asString();
                    log->addMessage("RPC call #" + std::to_string(callNumber) + " method: " + method, Log::DEBUG);
                    response = handleRpcRequest(request);
                }
            } catch (const DSAsset::ApiError& e) {
                Json::Value err(Json::objectValue);
                err["result"] = Json::nullValue;
                err["error"]["code"] = e.code;
                err["error"]["message"] = e.message;
                err["error"]["data"]["diagnostic"] = e.diagnostic;
                err["id"] = Json::nullValue;
                response = err;
                error = true;
            } catch (const DigiByteException& e) {
                // Stub / probe connections: DigiByteException's ctor wraps the
                // raw message in "Error during parsing of >>...<<" because it
                // tries to JSON-parse the message, so match on the wrapped
                // form. Dashboard's RPC liveness probe (TCP connect + close)
                // produces this on every check.
                const std::string& em = e.getMessage();
                if (em == "empty" || em.find(">>empty<<") != std::string::npos) return;
                log->addMessage("Expected exception in RPC call #" + std::to_string(callNumber) + ": " + em, Log::DEBUG);
                response = createErrorResponse(e.getCode(), em, request);
                error = true;
            } catch (const std::exception& e) {
                log->addMessage("Unexpected exception in RPC call #" + std::to_string(callNumber) + ": " + e.what(), Log::DEBUG);
                //surface the real reason - "Unexpected Error" alone cost hours of debugging
                //(the detail used to exist only at DEBUG log level)
                response = createErrorResponse(RPC_MISC_ERROR, std::string("Unexpected Error: ") + e.what(), request);
                error = true;
            } catch (...) {
                log->addMessage("Unknown exception in RPC call #" + std::to_string(callNumber), Log::DEBUG);
                response = createErrorResponse(RPC_MISC_ERROR, "Unexpected Error", request);
                error = true;
            }

            sendResponse(*socket, response);
            if (error && _showParamsOnError && request.isMember("params")) {
                //never the params of a key, passphrase or wallet-file command: they are the secret
                std::string method = (request.isMember("method") && request["method"].isString()) ? request["method"].asString() : "";
                std::string shown = isCoreAdminMethod(method) ? "(not logged for " + method + ")" : request["params"].toStyledString();
                log->addMessage("RPC call #" + std::to_string(callNumber) + " params: " + shown, Log::DEBUG);
            }
        } catch (const std::exception& e) {
            log->addMessage("Unexpected exception trying to reply to RPC call #" + std::to_string(callNumber) + ": " + e.what(), Log::DEBUG);
        } catch (...) {
            log->addMessage("Unknown exception trying to reply to RPC call #" + std::to_string(callNumber), Log::DEBUG);
        }


        //calculate time taken
        auto duration = std::chrono::steady_clock::now() - startTime;
        log->addMessage("RPC call #" + std::to_string(callNumber) + " finished in " + to_string(std::chrono::duration_cast<std::chrono::microseconds>(duration).count()) + " us", Log::DEBUG);
    }

    /**
     * Reads a full HTTP request off the socket and returns its parsed JSON body.
     * Reads the first chunk, splits headers from body at the blank line, rejects
     * empty reads ("empty") and header-less requests, enforces Basic Auth via
     * basicAuth(), then reads the remainder of the body up to Content-Length and
     * parses it as JSON. Throws DigiByteException on empty/malformed request,
     * failed auth (HTTP_UNAUTHORIZED) or JSON parse error (RPC_PARSE_ERROR).
     * @param socket connected client socket to read from
     * @return the parsed JSON-RPC request document
     */
    Value Server::parseRequest(tcp::socket& socket) {
        // Socket timeouts as a backstop only: on Linux asio's blocking read and write
        // ignore them (they just wait again), so the deadlines below are enforced by
        // waitForSocket before every read and in sendResponse.
#ifdef _WIN32
        DWORD sockTimeout = 10000; // ms
        setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&sockTimeout), sizeof(sockTimeout));
        setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sockTimeout), sizeof(sockTimeout));
#else
        struct timeval sockTimeout; sockTimeout.tv_sec = 10; sockTimeout.tv_usec = 0;
        setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const void*>(&sockTimeout), sizeof(sockTimeout));
        setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const void*>(&sockTimeout), sizeof(sockTimeout));
#endif

        // Read the HTTP request headers. LOOP read_some until the blank line that
        // terminates the headers: a single read_some can return as soon as ANY
        // bytes arrive (headers split across TCP segments, common under load / via
        // proxies) or the headers may exceed one 1KB buffer (long Authorization /
        // cookies), both of which used to spuriously fail a valid request with
        // "No request body found". Bounded so a client can't stream headers
        // forever. (B-NET2)
        string requestStr;
        size_t bodyStart = string::npos;
        const size_t MAX_HEADERS = 64 * 1024;
        char data[1024];
        //The socket timeouts above apply per read, so a client sending one byte every 9 s kept a
        //worker for hours (64 KB of headers), and 16 such clients - with no login - stopped the
        //RPC answering anyone, the operator scripts' clean shutdown included.  Bound the whole
        //request instead: headers within 10 s, the body within 60 s.
        const auto requestStart = std::chrono::steady_clock::now();
        const auto headerDeadline = requestStart + std::chrono::seconds(10);
        const auto bodyDeadline = requestStart + std::chrono::seconds(60);
        while (true) {
            try {
                waitForSocket(socket, false, headerDeadline, "Request headers too slow");
            } catch (const DigiByteException&) {
                //connected and never sent a byte: drop it quietly, like a closed probe
                if (requestStr.empty()) throw DigiByteException(HTTP_BAD_REQUEST, "empty");
                throw;
            }
            size_t length = 0;
            try {
                length = socket.read_some(boost::asio::buffer(data, sizeof(data)));
            } catch (const std::exception&) {
                // connection closed / read error mid-headers
                if (requestStr.empty()) throw DigiByteException(HTTP_BAD_REQUEST, "empty");
                break;
            }
            if (length == 0) { // no client connected (stub accept or closed connection)
                if (requestStr.empty()) throw DigiByteException(HTTP_BAD_REQUEST, "empty");
                break;
            }
            requestStr.append(data, length);
            bodyStart = requestStr.find("\r\n\r\n");
            if (bodyStart != string::npos) break; // got the full header block
            if (requestStr.size() > MAX_HEADERS) throw DigiByteException(HTTP_BAD_REQUEST, "Request headers too large");
        }
        if (bodyStart == string::npos) {
            throw DigiByteException(HTTP_BAD_REQUEST, "Invalid HTTP request: No request body found.");
        }
        string headers = requestStr.substr(0, bodyStart);

        //verify the authentication
        if (!basicAuth(headers)) {
            throw DigiByteException(HTTP_UNAUTHORIZED, "Invalid HTTP request: No valid authentication provided.");
        }

        // Find the Content-Length header. A missing/garbage value would make
        // stoi throw; a huge value would make the read loop below exhaust
        // memory. Validate and cap it. (audit low)
        int contentLength = 0;
        try {
            contentLength = stoi(getHeader(headers, "Content-Length"));
        } catch (...) {
            throw DigiByteException(HTTP_BAD_REQUEST, "Invalid or missing Content-Length");
        }
        const int MAX_BODY = (_mode == Mode::DSAsset) ? static_cast<int>(DSAsset::MAX_BODY_BYTES)
                                                      : 16 * 1024 * 1024; // 16 MB is far beyond any real RPC call
        if (contentLength < 0 || contentLength > MAX_BODY) {
            throw DigiByteException(HTTP_BAD_REQUEST, "Request body length out of range");
        }

        // Prepare to read the body
        std::string jsonContent = requestStr.substr(bodyStart + 4);
        int remainingContent = contentLength - jsonContent.size();

        // Read the rest of the body if not all content was received
        while (remainingContent > 0) {
            waitForSocket(socket, false, bodyDeadline, "Request body too slow");
            char buffer[1024];
            std::size_t bytesRead = socket.read_some(boost::asio::buffer(buffer, std::min(remainingContent, static_cast<int>(sizeof(buffer)))));
            jsonContent.append(buffer, bytesRead);
            remainingContent -= static_cast<int>(bytesRead);
        }

        // Parse the JSON content
        Json::CharReaderBuilder readerBuilder;
        if (_mode == Mode::DSAsset) {
            //DSIP-0001: one strict JSON object, no duplicate keys, no comments, nothing after it
            Json::CharReaderBuilder::strictMode(&readerBuilder.settings_);
            readerBuilder["rejectDupKeys"] = true;
            readerBuilder["failIfExtra"] = true;
            readerBuilder["allowSpecialFloats"] = false;
            readerBuilder["stackLimit"] = static_cast<int>(DSAsset::MAX_JSON_DEPTH);
        }
        Json::Value doc;
        istringstream jsonContentStream(jsonContent);
        string errs;

        if (!Json::parseFromStream(readerBuilder, jsonContentStream, &doc, &errs)) {
            if (_mode == Mode::DSAsset) throw DSAsset::ApiError(DSAsset::ERR_PARSE, "INVALID_REQUEST", "JSON parsing error: " + errs);
            throw DigiByteException(RPC_PARSE_ERROR, "JSON parsing error: " + errs);
        }

        return doc;
    }

    /**
     * Extracts a single HTTP header's value from the raw header block. Matching
     * is case-insensitive on the header name, but the returned value is sliced
     * from the original (case-preserved) text. Throws DigiByteException
     * (HTTP_BAD_REQUEST) if the header is absent.
     * @param headers raw header block (everything before the blank line)
     * @param wantedHeader header name to look up, e.g. "Content-Length"
     * @return the header's value with no surrounding "Name: " or CRLF
     */
    string Server::getHeader(const string& headers, const string& wantedHeader) {
        //find the auth header
        string lowerHeaders = headers;
        string lowerWantedHeader = wantedHeader;
        transform(lowerHeaders.begin(), lowerHeaders.end(), lowerHeaders.begin(), ::tolower);
        transform(lowerWantedHeader.begin(), lowerWantedHeader.end(), lowerWantedHeader.begin(), ::tolower);

        // Match the header name only at a LINE START (start of the block, or just
        // after a CRLF), not anywhere in the block - otherwise a value embedded in
        // one header (e.g. "X-Foo: content-length: 3") could be returned for
        // another, letting a crafted request desync the body-length / credential
        // parse. (B-NET4)
        const string needle = lowerWantedHeader + ": ";
        size_t start = string::npos;
        for (size_t pos = 0; (pos = lowerHeaders.find(needle, pos)) != string::npos; pos = pos + 1) {
            if (pos == 0 || (pos >= 2 && lowerHeaders.compare(pos - 2, 2, "\r\n") == 0)) { start = pos; break; }
        }
        if (start == string::npos) throw DigiByteException(HTTP_BAD_REQUEST, wantedHeader + " header not found");
        size_t end = lowerHeaders.find("\r\n", start);
        size_t headerLength = lowerWantedHeader.length() + 2; //+2 for ": "
        return headers.substr(start + headerLength, end - start - headerLength);
    }

    /**
     * Validates HTTP Basic Auth. Pulls the Authorization header, strips the
     * "Basic " prefix, base64-decodes the credentials and compares them against
     * the configured "user:password".
     * @param headers raw HTTP header block
     * @return true if the supplied credentials match the configured ones
     */
    // Basic authentication function
    bool Server::basicAuth(const string& headers) {
        string authHeader = getHeader(headers, "Authorization");

        // A short/garbage Authorization value must be a clean auth FAILURE, not a
        // std::out_of_range from substr (which escaped as a generic 500).
        if (authHeader.size() < 6) return false;

        // Extract and decode the base64-encoded credentials
        string base64Credentials = authHeader.substr(6); // Remove "Basic "
        string decoded = base64Decode(base64Credentials);

        return (decoded == _username + ":" + _password);
    }

    /**
     * Core dispatch for one RPC call. Rejects methods not permitted by the
     * rpcallow list (throws RPC_FORBIDDEN_BY_SAFE_MODE). Returns a cached
     * response if one is still valid. Otherwise invokes the in-process handler
     * from the `methods` table, or falls back to forwarding the call to DigiByte
     * Core via sendcommand — marking non-block-stable Core commands (those not
     * in cacheableRpcCommands) as non-cacheable. The resulting response is added
     * to the cache and returned as JSON.
     * @param methodName RPC method name
     * @param params JSON params array (or null)
     * @param id JSON-RPC id echoed back in the response (default 1)
     * @return the JSON-RPC result/response for this call
     */
    Value Server::executeCall(const std::string& methodName, const Json::Value& params, const Json::Value& id) {
        AppMain* app = AppMain::GetInstance();

        //DSIP-0001: dsasset_* belong to the dedicated listener only.  Refused here before the
        //rpcallow check so that rpcallow*=1 can never forward them to DigiByte Core.
        if (isDSAssetMethodName(methodName)) {
            throw DigiByteException(RPC_METHOD_NOT_FOUND, "Method not found (dsasset_* methods are served only by the dedicated dsasset listener)");
        }

        //see if method on approved list
        if (!isRPCAllowed(methodName)) throw DigiByteException(RPC_FORBIDDEN_BY_SAFE_MODE, methodName + " is forbidden");

        //see if cached
        Response response;
        if (app->getRpcCache()->isCached(methodName, params, response)) return response.toJSON(id);

        //see if custom method handler
        if (methods.find(methodName) != methods.end()) {
            // Method exists in the map, so call it and set the result
            response = methods[methodName](params);
        } else {
            // Method does not exist in the map, fallback to sending to DigiByte core
            Json::Value walletResponse = app->getDigiByteCore()->sendcommand(methodName, params);
            response.setResult(walletResponse);

            //if the method is not it cacheableRpcCommands then disable caching
            if (std::find(cacheableRpcCommands.begin(), cacheableRpcCommands.end(), methodName) == cacheableRpcCommands.end()) {
                response.setBlocksGoodFor(-1);
            }
        }

        //cache response
        app->getRpcCache()->addResponse(methodName, params, response);

        //return as json
        return response.toJSON(id);
    }

    /**
     * Validates and unpacks a parsed JSON-RPC request, then dispatches it.
     * Extracts the optional "id" (null if absent), requires a string "method"
     * (else RPC_METHOD_NOT_FOUND), and requires "params" — if present — to be an
     * array (else RPC_INVALID_PARAMS). Forwards to executeCall().
     * @param request parsed JSON-RPC request object
     * @return the JSON-RPC response for the call
     */
    Value Server::handleRpcRequest(const Value& request) {
        Json::Value id;

        //lets get the id(user defined value they can use as a reference)
        if (request.isMember("id")) {
            id = request["id"];
        } else {
            id = Value(Json::nullValue);
        }

        //lets get the command the user wants
        if (!request.isMember("method") || !request["method"].isString()) {
            throw DigiByteException(RPC_METHOD_NOT_FOUND, "Method not found");
        }
        string methodName = request["method"].asString();

        //lets check params is present
        if (request.isMember("params") && !request["params"].isArray()) {
            throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");
        }
        const Json::Value& params = request.isMember("params") ? request["params"] : Value(Json::nullValue);

        return executeCall(methodName, params, id);
    }


    /**
     * Builds a JSON-RPC error response object with null result and an
     * {code, message} error member, echoing the request's id when present.
     * @param code JSON-RPC error code
     * @param message human-readable error text
     * @param request originating request (used only to echo its id)
     * @return the assembled error response object
     */
    Value Server::createErrorResponse(int code, const string& message, const Value& request) {
        // Create a JSON-RPC error response
        Json::Value response;
        response["result"] = Json::nullValue;
        Json::Value error;
        error["code"] = code;
        error["message"] = message;
        response["error"] = error;
        if (request.isMember("id")) response["id"] = request["id"];
        return response;
    }

    /**
     * Serializes a JSON response to compact (un-indented) text, wraps it in a
     * minimal HTTP/1.1 200 OK message with Content-Length and JSON content type,
     * and writes it to the socket.
     * @param socket connected client socket to write to
     * @param response JSON value to send as the body
     */
    void Server::sendResponse(tcp::socket& socket, const Value& response) {
        Json::StreamWriterBuilder writer;
        writer.settings_["indentation"] = "";

        // Serialize JSON object to string.
        string jsonResponse = writeString(writer, response);

        // Create the HTTP response string.
        string httpResponse = "HTTP/1.1 200 OK\r\n";
        httpResponse += "Content-Length: " + to_string(jsonResponse.length()) + "\r\n";
        httpResponse += "Content-Type: application/json\r\n\r\n";
        httpResponse += jsonResponse;

        // Write the HTTP response to the socket.  A client that never reads its reply held the
        // worker in a blocking write - forever on Linux, where asio ignores SO_SNDTIMEO - so the
        // reply gets 60 s.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        size_t sent = 0;
        while (sent < httpResponse.length()) {
            waitForSocket(socket, true, deadline, "Reply not read");
            sent += socket.write_some(boost::asio::buffer(httpResponse.data() + sent, httpResponse.length() - sent));
        }
    }


    /*
     ██████╗ ███████╗████████╗████████╗███████╗██████╗ ███████╗
    ██╔════╝ ██╔════╝╚══██╔══╝╚══██╔══╝██╔════╝██╔══██╗██╔════╝
    ██║  ███╗█████╗     ██║      ██║   █████╗  ██████╔╝███████╗
    ██║   ██║██╔══╝     ██║      ██║   ██╔══╝  ██╔══██╗╚════██║
    ╚██████╔╝███████╗   ██║      ██║   ███████╗██║  ██║███████║
     ╚═════╝ ╚══════╝   ╚═╝      ╚═╝   ╚══════╝╚═╝  ╚═╝╚══════╝
     */
    bool Server::isDSAssetMethodName(const std::string& method) {
        std::string lower = method;
        transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        return lower.rfind("dsasset_", 0) == 0;
    }

    /**
     * DSAsset mode dispatch: the envelope must be a single object with only jsonrpc, id, method
     * and params; params must be present.  Only the fixed DSAsset method table is consulted -
     * no cache, no rpcallow, no fallback to DigiByte Core.
     */
    Value Server::handleDSAssetRequest(const Value& request) {
        if (!request.isObject()) throw DSAsset::ApiError(DSAsset::ERR_INVALID_REQUEST, "INVALID_REQUEST", "the request must be a single JSON object (no batches)");
        for (const std::string& key: request.getMemberNames()) {
            if ((key != "jsonrpc") && (key != "id") && (key != "method") && (key != "params")) {
                throw DSAsset::ApiError(DSAsset::ERR_INVALID_REQUEST, "INVALID_REQUEST", "unknown request member '" + key + "'");
            }
        }
        if (request.isMember("jsonrpc") && (!request["jsonrpc"].isString() ||
                                            ((request["jsonrpc"].asString() != "1.0") && (request["jsonrpc"].asString() != "2.0")))) {
            throw DSAsset::ApiError(DSAsset::ERR_INVALID_REQUEST, "INVALID_REQUEST", "jsonrpc must be \"1.0\" or \"2.0\"");
        }
        Json::Value id = request.isMember("id") ? request["id"] : Json::Value(Json::nullValue);
        if (!id.isNull() && !id.isString() && !id.isIntegral()) {
            throw DSAsset::ApiError(DSAsset::ERR_INVALID_REQUEST, "INVALID_REQUEST", "id must be a string, an integer or null");
        }
        if (!request.isMember("method") || !request["method"].isString()) {
            throw DSAsset::ApiError(DSAsset::ERR_INVALID_REQUEST, "INVALID_REQUEST", "method must be a string");
        }
        if (!request.isMember("params")) throw DSAsset::ApiError(DSAsset::ERR_INVALID_PARAMS, "INVALID_REQUEST", "params is required");
        std::string methodName = request["method"].asString();
        Json::Value response(Json::objectValue);
        response["id"] = id;
        try {
            response["result"] = DSAsset::dispatch(methodName, request["params"]);
            response["error"] = Json::nullValue;
        } catch (const DSAsset::ApiError& e) {
            response["result"] = Json::nullValue;
            response["error"]["code"] = e.code;
            response["error"]["message"] = e.message;
            response["error"]["data"]["diagnostic"] = e.diagnostic;
        } catch (const std::exception& e) {
            response["result"] = Json::nullValue;
            response["error"]["code"] = DSAsset::ERR_UNAVAILABLE;
            response["error"]["message"] = std::string("internal error: ") + e.what();
            response["error"]["data"]["diagnostic"] = "INTERNAL_ERROR";
        }
        return response;
    }

    unsigned int Server::getPort() {
        return _port;
    }

    /**
     * True if method is shaped like an RPC method name: 1-64 letters, digits or underscores.
     * The async* methods build a file name under cache/ from it, so anything else (a "..",
     * a slash, a drive letter) must be refused before it gets near a path.
     */
    bool Server::isValidMethodName(const string& method) {
        if (method.empty() || (method.size() > 64)) return false;
        for (char c: method) {
            if (!isalnum(static_cast<unsigned char>(c)) && (c != '_')) return false;
        }
        return true;
    }

    /**
     * True if method names a method this node can run: one of its own handlers, or one
     * the rpcallow settings let through to DigiByte Core. Also requires isValidMethodName.
     */
    bool Server::isKnownMethod(const string& method) {
        if (!isValidMethodName(method)) return false;
        if (methods.find(method) != methods.end()) return true;
        return isRPCAllowed(method);
    }

    /**
     * The RPC methods the bundled operator scripts depend on, allowed by default (see
     * isRPCAllowed).  Keep in step with $NodeToolRpc in setup-digiasset.ps1.
     */
    bool Server::isOperatorToolMethod(const string& method) {
        return (method == "version") || (method == "syncstate") || (method == "getnodestats") ||
               (method == "getipfscount") || (method == "shutdown");
    }

    /**
     * Decides whether a method may be served, per the config's rpcallow map. An
     * explicit entry wins; otherwise the cached wildcard default is used, which
     * is computed once (lazily) from the "*" entry. The temporary self-recursion
     * guard (_allowRPCDefault set to 0 before the "*" lookup) prevents an
     * infinite loop while resolving the wildcard.
     * @param method RPC method name
     * @return true if the method is allowed
     */
    bool Server::isCoreAdminMethod(const string& method) {
        //DigiByte Core commands that give away keys, read or write files on the Core machine,
        //swap or reconfigure the wallet, or take the node or its network down - and the wallet
        //commands that choose coins themselves, which could spend a coin carrying assets as plain
        //DGB and destroy them (send, sendtoaddress and sendmany are wrapped by this project's own
        //methods instead, with every asset coin locked first).  Forwarded only
        //when the config names them one by one (rpcallow<method>=1); "allow all"(rpcallow*=1,
        //which the first-run setup offers) does not reach them.  Nothing this node or its scripts
        //run needs them through this port: the scripts that back up or load wallets talk to
        //Core's own RPC.
        static const std::set<std::string> adminMethods = {
                //keys and wallet files
                "dumpprivkey", "dumpwallet", "backupwallet", "importprivkey", "importwallet", "importmulti",
                "importdescriptors", "importaddress", "importpubkey", "importprunedfunds", "removeprunedfunds",
                "sethdseed", "signmessage", "signmessagewithprivkey", "dumpmasterprivkey", "listdescriptors",
                //wallet passphrase and lifecycle
                "walletpassphrase", "walletpassphrasechange", "encryptwallet", "createwallet", "loadwallet",
                "unloadwallet", "restorewallet", "migratewallet", "upgradewallet",
                //files on the Core machine
                "dumptxoutset", "loadtxoutset", "savemempool", "importmempool",
                //node and network control
                "stop", "setban", "clearbanned", "addnode", "disconnectnode", "setnetworkactive",
                "invalidateblock", "reconsiderblock", "preciousblock", "pruneblockchain", "logging",
                "setmocktime", "submitblock", "submitheader", "generatetoaddress", "generateblock",
                //wallet commands that pick coins themselves (asset coins are not protected there),
                //and lockunspent, which could unlock the coins a protected send just locked
                "fundrawtransaction", "walletcreatefundedpsbt", "bumpfee", "psbtbumpfee", "sendall",
                "lockunspent"};
        return (methods.find(method) == methods.end()) && (adminMethods.count(method) > 0);
    }

    bool Server::isRPCAllowed(const string& method) {
        auto it = _allowedRPC.find(method);
        if (it == _allowedRPC.end()) {
            if (isCoreAdminMethod(method)) return false; //see isCoreAdminMethod: "*" never covers these
            //The operator tools - monitor-node.ps1, the snapshot scripts, the updaters - need
            //these to read sync state and to stop the node cleanly.  A config with no rpcallow
            //lines, or rpcallow*=false as example.cfg ships, refused them all, and a node that
            //cannot be stopped cleanly gets force-killed (a torn chain.db).  So they are
            //allowed unless the config names them explicitly (rpcallow<method>=0 still wins).
            //Read-only apart from shutdown; the RPC listens on loopback and needs rpcuser/
            //rpcpassword either way
            if (isOperatorToolMethod(method)) return true;
            if (_allowRPCDefault == -1) {
                _allowRPCDefault = 0; //default.  must set to prevent possible infinite loop
                _allowRPCDefault = isRPCAllowed("*") ? 1 : 0;
            }
            return _allowRPCDefault;
        }
        return it->second;
    }

} // namespace RPC