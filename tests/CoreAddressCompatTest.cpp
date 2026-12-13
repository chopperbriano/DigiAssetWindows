//
// P02-D01 reproduction / regression (DigiScript Phase 02.1, section 3).
//
// Stock DigiByte Core v9.26.7 emits a singular scriptPubKey "address" (no "addresses" array, no
// reqSigs) from getrawtransaction, decoderawtransaction, gettxout and verbose getblock.  Every
// typed DigiByteCore wrapper must return the same destination for the same output.  Runs only
// against the isolated regtest Core fixture (config.cfg dstestisolated=1, verified by
// TestEnvironmentGuard); skips otherwise.
//
#include "Config.h"
#include "DigiByteCore.h"
#include "gtest/gtest.h"
#include <string>
#include <vector>

namespace {
    bool isolatedCore(DigiByteCore& dgb) {
        try {
            Config c("config.cfg");
            if (!c.getBool("dstestisolated", false)) return false;
            dgb.setFileName("config.cfg");
            dgb.makeConnection();
            return dgb.getBlockCount() > 0;
        } catch (...) {
            return false;
        }
    }
} // namespace

TEST(CoreAddressCompat, typedWrappersAgreeOnV9SingularAddress) {
    DigiByteCore dgb;
    if (!isolatedCore(dgb)) GTEST_SKIP() << "needs the isolated regtest Core fixture (dstestisolated=1)";

    //a confirmed, unspent coinbase output paying a standard address
    Json::Value p(Json::arrayValue);
    p.append(dgb.getBlockHash(1));
    p.append(2);
    Json::Value block = dgb.sendcommand("getblock", p);
    const Json::Value& tx = block["tx"][0];
    const std::string txid = tx["txid"].asString();
    const std::string hex = tx["hex"].asString();
    const Json::Value& spk = tx["vout"][0]["scriptPubKey"];
    ASSERT_TRUE(spk.isMember("address")) << "Core did not emit the singular v9 field";
    ASSERT_FALSE(spk.isMember("addresses")) << "Core emitted the v7 plural field";
    const std::vector<std::string> expected{spk["address"].asString()};

    getrawtransaction_t raw = dgb.getrawtransaction(txid, true);
    EXPECT_EQ(raw.vout[0].scriptPubKey.addresses, expected) << "getrawtransaction";

    decoderawtransaction_t decoded = dgb.decoderawtransaction(hex);
    EXPECT_EQ(decoded.vout[0].scriptPubKey.addresses, expected) << "decoderawtransaction";

    utxoinfo_t out = dgb.gettxout(txid, 0, true);
    EXPECT_EQ(out.scriptPubKey.addresses, expected) << "gettxout";

    std::vector<std::string> shared;
    DigiByteCore::extractScriptPubKeyAddresses(spk, shared);
    EXPECT_EQ(shared, expected) << "verbose getblock path (extractScriptPubKeyAddresses)";
}
