//
// Fail-closed test environment guard (DigiScript Phase 02.1, section 6).
//
// Runs once, before any test, in both test executables.  The suites read config.cfg from the
// working directory and some of them write: they fund and lock wallet coins, pin IPFS files and
// bind RPC ports.  A developer's real config.cfg (or the old generated default, which named the
// mainnet Core RPC port 14022, the asset RPC port 14024 and a local IPFS daemon) pointed them at
// production services.  The guard refuses to run any test unless one of these holds:
//
//   - config.cfg is NOT marked isolated: then it must not name a production port, and neither
//     a DigiByte Core nor an IPFS API may answer at the configured endpoints (tests needing
//     them skip, as before);
//   - config.cfg IS marked isolated (dstestisolated=1, dstestgenesis=<regtest genesis>): then a
//     Core that answers must be regtest, report exactly that genesis, and have no peers.
//
// A refusal exits the process with status 3 before any test body runs.
//
#include "Config.h"
#include "DSAsset/NetworkProfile.h"
#include "DigiByteCore.h"
#include "gtest/gtest.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

    //true if something accepts a TCP connection at host:port within ~700 ms
    bool tcpAnswers(const std::string& host, int port) {
        if ((port <= 0) || (port > 65535)) return false;
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return false;
        bool ok = false;
        for (addrinfo* a = res; a && !ok; a = a->ai_next) {
#ifdef _WIN32
            SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
#else
            int s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (s < 0) continue;
            fcntl(s, F_SETFL, O_NONBLOCK);
#endif
            connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen));
            fd_set w;
            FD_ZERO(&w);
            FD_SET(s, &w);
            timeval tv{0, 700000};
            if (select(static_cast<int>(s) + 1, nullptr, &w, nullptr, &tv) == 1) {
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
                ok = (err == 0);
            }
#ifdef _WIN32
            closesocket(s);
#else
            close(s);
#endif
        }
        freeaddrinfo(res);
        return ok;
    }

    //host and port of an http://host:port/... URL ("" / 0 if it does not parse)
    void hostPort(const std::string& url, std::string& host, int& port) {
        host.clear();
        port = 0;
        size_t p = url.find("://");
        if (p == std::string::npos) return;
        std::string rest = url.substr(p + 3);
        rest = rest.substr(0, rest.find('/'));
        size_t c = rest.rfind(':');
        if (c == std::string::npos) return;
        host = rest.substr(0, c);
        try {
            port = std::stoi(rest.substr(c + 1));
        } catch (...) {
            port = 0;
        }
    }

    std::string check() {
        {
            std::ifstream f("config.cfg");
            if (!f.good()) return ""; //nothing configured: nothing can be reached through it
        }
        Config c("config.cfg");
        const bool isolated = c.getBool("dstestisolated", false);
        const std::string coreHost = c.getString("rpcbind", "127.0.0.1");
        const int corePort = c.getInteger("rpcport", 14022); //DigiByteCore's own default
        const int assetPort = c.getInteger("rpcassetport", 14024);
        std::string ipfsHost;
        int ipfsPort = 0;
        hostPort(c.getString("ipfspath", "http://localhost:5001/api/v0/"), ipfsHost, ipfsPort);
        static const std::set<int> production = {14022, 14023, 14024, 12024, 5001};

        if (!isolated) {
            if (production.count(corePort) || production.count(assetPort) || production.count(ipfsPort)) {
                return "config.cfg names a production port (Core rpcport " + std::to_string(corePort) + ", rpcassetport " +
                       std::to_string(assetPort) + ", ipfs " + std::to_string(ipfsPort) +
                       ") and is not marked dstestisolated=1";
            }
            if (tcpAnswers(coreHost, corePort)) {
                return "something answers at the configured Core endpoint " + coreHost + ":" + std::to_string(corePort) +
                       " but config.cfg is not marked as an isolated test instance (dstestisolated=1)";
            }
            if (!ipfsHost.empty() && tcpAnswers(ipfsHost, ipfsPort)) {
                return "an IPFS API answers at " + ipfsHost + ":" + std::to_string(ipfsPort) +
                       " but config.cfg is not marked as an isolated test instance";
            }
            return "";
        }

        //isolated: whatever answers must be the disposable regtest node named by the config
        const std::string expected = c.getString("dstestgenesis", "");
        if (expected != DSAsset::REGTEST_GENESIS) return "dstestgenesis must be the regtest genesis";
        if ((coreHost != "127.0.0.1") && (coreHost != "localhost")) return "isolated tests require a loopback Core";
        if (production.count(corePort) || production.count(assetPort)) return "isolated config uses a production port";
        if (!tcpAnswers(coreHost, corePort)) return ""; //not running: Core tests skip
        try {
            DigiByteCore dgb;
            dgb.setFileName("config.cfg");
            dgb.makeConnection();
            Json::Value none(Json::arrayValue);
            Json::Value info = dgb.sendcommand("getblockchaininfo", none);
            Json::Value p(Json::arrayValue);
            p.append(0);
            std::string genesis = dgb.sendcommand("getblockhash", p).asString();
            Json::Value net = dgb.sendcommand("getnetworkinfo", none);
            if (info["chain"].asString() != "regtest") return "connected Core is chain " + info["chain"].asString() + ", not regtest";
            if (genesis != expected) return "connected Core genesis " + genesis + " is not " + expected;
            if (net["connections"].asInt() != 0) return "connected regtest Core has peers";
        } catch (const std::exception& e) {
            return std::string("could not verify the connected Core: ") + e.what();
        }
        return "";
    }

    class IsolatedEnvironmentGuard : public ::testing::Environment {
    public:
        void SetUp() override {
            std::string why = check();
            if (!why.empty()) {
                std::fprintf(stderr, "\nREFUSING TO RUN TESTS (fail-closed environment guard): %s\n", why.c_str());
                std::fflush(stderr);
                std::_Exit(3);
            }
        }
    };

    ::testing::Environment* const guard = ::testing::AddGlobalTestEnvironment(new IsolatedEnvironmentGuard);

} // namespace
