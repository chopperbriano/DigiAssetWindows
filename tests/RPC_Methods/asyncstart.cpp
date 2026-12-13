//
// Tests for RPC::Methods::asyncstart — validates parameter handling.
//

#include "AppMain.h"
#include "RPC/MethodList.h"
#include "RPC/Cache.h"
#include "RPC/Server.h"
#include "gtest/gtest.h"
#include <fstream>

#include <jsoncpp/json/value.h>
#include <string>

using namespace std;

TEST(RPC_asyncstart, invalidParams_noArgs_throws) {
    bool threw = false;
    try {
        Json::Value params = Json::arrayValue;
        RPC::Methods::asyncstart(params);
    } catch (const DigiByteException&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
}

TEST(RPC_asyncstart, invalidParams_nonStringMethod_throws) {
    bool threw = false;
    try {
        Json::Value params = Json::arrayValue;
        params.append(999); // method name must be a string
        RPC::Methods::asyncstart(params);
    } catch (const DigiByteException&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
}

namespace {
    // Isolated fixture for the queue-length test (DigiScript Phase 02.1, section 6).  asyncstart
    // validates the method name against AppMain's RPC server; outside a running node there is
    // none, which was the baseline "Not available" failure.  Provide a loopback-only server on a
    // test port with throwaway credentials and its own RPC cache.  Both are deliberately leaked:
    // asyncstart's detached worker may still use them while the process exits.
    void ensureIsolatedRpcServer() {
        static bool ready = false;
        if (ready) return;
        const std::string cfg = "asyncstartIsolated.cfg";
        std::ofstream out(cfg);
        out << "rpcuser=asynctest\nrpcpassword=asynctest\nrpcassetbind=127.0.0.1\n"
            << "rpcassetport=59113\nrpcparallel=1\nrpcallow*=0\nrpcallowversion=1\n";
        out.close();
        AppMain::GetInstance()->setRpcCache(new RPC::Cache());
        auto* server = new RPC::Server(cfg);
        AppMain::GetInstance()->setRpcServer(server);
        ready = true;
    }
} // namespace

TEST(RPC_asyncstart, validMethodName_returnsQueueLength) {
    ensureIsolatedRpcServer();
    Json::Value params = Json::arrayValue;
    params.append("version"); // valid method name (string)
    auto response = RPC::Methods::asyncstart(params);
    Json::Value json = response.toJSON(1);
    // Result should be the queue length (an integer >= 0)
    EXPECT_TRUE(json["result"].isIntegral() || json["result"].isNumeric());
}
