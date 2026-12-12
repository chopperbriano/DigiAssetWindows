//
// Unit tests for pool/PeerIdent.h: which registrations the pool accepts, which
// URLs it will fetch on request, and which rows get paid. Included by relative
// path like StoragePlanTest; the header is standalone.
//
// What has to hold, because each one is a way to take or block payouts:
//   - a peerId with anything after the id, or an id buried mid-string, is refused;
//   - one node is paid once, however many addresses it has registered from;
//   - a different secret claiming an owned id is never paid;
//   - an id whose owner has been gone 30 days can be claimed again;
//   - a router restart keeps a node's proof and its grace period;
//   - an announced pool URL, or a registered multiaddr, can't point at
//     loopback or the LAN.
//

#include "gtest/gtest.h"
#include "../pool/PeerIdent.h"

using namespace PeerIdent;

namespace {
    const std::string ID_A = "12D3KooWB6DYHyEQGpijUkHowgHBVomYU7RskiNxydXQFwkTM3Zs";
    const std::string ID_B = "12D3KooWSogCXk7nR3cD1n3n4N8vD1N4cD1n3n4N8vD1N4cD1n3n";
    const int64_t DAY = 86400;
    const int64_t NOW = 1000 * DAY;

    Row row(const std::string& peerId, const std::string& secret, int64_t firstSeen, int64_t lastSeen, bool eligible = true) {
        Row r;
        r.peerId = peerId;
        r.secret = secret;
        r.firstSeen = firstSeen;
        r.lastSeen = lastSeen;
        r.eligible = eligible;
        return r;
    }
}

TEST(PeerIdentTest, ExtractsTheLastP2pSegment) {
    EXPECT_EQ(extractPeerId("/ip4/1.2.3.4/tcp/4001/p2p/" + ID_A), ID_A);
    EXPECT_EQ(extractPeerId(ID_A), ID_A);
    EXPECT_EQ(extractPeerId("/ip4/1.2.3.4/tcp/4001/p2p/" + ID_B + "/p2p-circuit/p2p/" + ID_A), ID_A);
}

TEST(PeerIdentTest, AcceptsRealRegistrations) {
    EXPECT_TRUE(isValidRegistration(ID_A));
    EXPECT_TRUE(isValidRegistration("/ip4/101.103.5.19/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(isValidRegistration("/ip6/2001:db8::1/udp/4001/quic-v1/p2p/" + ID_A));
    EXPECT_TRUE(isValidRegistration("/ip4/1.2.3.4/tcp/4001/p2p/QmYyQSo1c1Ym7orWxLYvCrM2EmxFTANf8wXmmE7DWjhx5N"));
}

TEST(PeerIdentTest, RefusesForgedRegistrations) {
    // The old substring self-check passed all of these as the pool's own node.
    EXPECT_FALSE(isValidRegistration("/ip4/1.2.3.4/tcp/4001/p2p/" + ID_A + "x"));
    EXPECT_FALSE(isValidRegistration("/ip4/1.2.3.4/tcp/4001/p2p/" + ID_A + "/extra"));
    EXPECT_FALSE(isValidRegistration("junk" + ID_A));
    EXPECT_FALSE(isValidRegistration("/ip4/1.2.3.4/tcp/4001/p2p/" + ID_A.substr(0, 20)));
    EXPECT_FALSE(isValidRegistration("/ip4/1.2.3.4 /p2p/" + ID_A));
    EXPECT_FALSE(isValidRegistration("/ip4/1.2.3.4/tcp/4001"));
    EXPECT_FALSE(isValidRegistration(""));
    EXPECT_FALSE(isValidRegistration(std::string(400, '/') + ID_A));
    EXPECT_FALSE(isValidPeerId("12D3KooW0OIl00000000000000000000000000000000000000000"));   // not base58
}

TEST(PeerIdentTest, PayoutAddressShapes) {
    EXPECT_TRUE(isPlausiblePayoutAddress("dgb1qxyz5ar6ccnhwwtfvq7mffm5d7cp6qqjq0x9n4m"));
    EXPECT_TRUE(isPlausiblePayoutAddress("dgb1p5cyxnuxmeuwuvkwfem96lqzszd02n6xdcjrs20cac6yqjjwudpxqn8wd5c"));
    EXPECT_TRUE(isPlausiblePayoutAddress("DRnHm1ixqYDdhYnHbvGyHQgSzyZ9TEnCJx"));
    EXPECT_TRUE(isPlausiblePayoutAddress("SNq2T1MgmXk4KR4Hb4bxDpnUNkDj4QhVSx"));
    EXPECT_FALSE(isPlausiblePayoutAddress("bc1qxyz5ar6ccnhwwtfvq7mffm5d7cp6qqjq0x9n4m"));
    EXPECT_FALSE(isPlausiblePayoutAddress("DRnHm1ixqYDdhYnHbvGyHQgSzyZ9TEnCJx\"}"));
    EXPECT_FALSE(isPlausiblePayoutAddress("D"));
    EXPECT_FALSE(isPlausiblePayoutAddress(""));
}

TEST(PeerIdentTest, ConstantTimeEquals) {
    EXPECT_TRUE(constTimeEquals("abc", "abc"));
    EXPECT_TRUE(constTimeEquals("", ""));
    EXPECT_FALSE(constTimeEquals("abc", "abd"));
    EXPECT_FALSE(constTimeEquals("abc", "abcd"));
    EXPECT_FALSE(constTimeEquals("", "a"));
}

TEST(PeerIdentTest, SafePoolUrls) {
    EXPECT_TRUE(isSafePoolUrl("https://pool.digistamp.co"));
    EXPECT_TRUE(isSafePoolUrl("http://pool-b.example.org:8080/x"));
    EXPECT_TRUE(isSafePoolUrl("https://64.182.71.39"));
    EXPECT_FALSE(isSafePoolUrl("http://127.0.0.1:5001"));
    EXPECT_FALSE(isSafePoolUrl("http://localhost:14022"));
    EXPECT_FALSE(isSafePoolUrl("http://foo.localhost"));
    EXPECT_FALSE(isSafePoolUrl("http://192.168.1.10"));
    EXPECT_FALSE(isSafePoolUrl("http://10.0.0.5"));
    EXPECT_FALSE(isSafePoolUrl("http://172.20.1.1"));
    EXPECT_FALSE(isSafePoolUrl("http://169.254.169.254/latest"));
    EXPECT_FALSE(isSafePoolUrl("http://0.0.0.0"));
    EXPECT_FALSE(isSafePoolUrl("http://[::1]:5001"));
    EXPECT_FALSE(isSafePoolUrl("http://user:pw@pool.example.org"));
    EXPECT_FALSE(isSafePoolUrl("http://intranet"));
    EXPECT_FALSE(isSafePoolUrl("ftp://pool.example.org"));
    EXPECT_FALSE(isSafePoolUrl("file:///C:/x"));
}

// Other spellings of a loopback/private address that resolvers accept.
TEST(PeerIdentTest, SafePoolUrlsRefuseAddressSpellings) {
    EXPECT_FALSE(isSafePoolUrl("http://127.1:2019/"));          //short form
    EXPECT_FALSE(isSafePoolUrl("http://0x7f.0.0.1/"));          //hex part
    EXPECT_FALSE(isSafePoolUrl("http://0177.0.0.1/"));          //octal part
    EXPECT_FALSE(isSafePoolUrl("http://127.0.0.1./"));          //trailing dot
    EXPECT_FALSE(isSafePoolUrl("http://pool.example.org./"));   //trailing dot on a name
    EXPECT_FALSE(isSafePoolUrl("http://10.0.0.01/"));           //leading zero
    EXPECT_FALSE(isSafePoolUrl("http://1.2.3.4.5/"));           //five parts
    EXPECT_TRUE(isSafePoolUrl("https://pool2.example.org"));    //digits inside a name are fine
    EXPECT_TRUE(isSafePoolUrl("https://8.8.8.8"));              //canonical public address
}

TEST(PeerIdentTest, OneNodeIsPaidOnceAfterAnIpChange) {
    // Router restart: same node, same secret, new address, new row.
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "s1", NOW - 90 * DAY, NOW - 2 * DAY),
        row("/ip4/2.2.2.2/tcp/4001/p2p/" + ID_A, "s1", NOW - 2 * DAY, NOW),
    };
    auto pay = payableRows(rows, NOW);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(pay[0], 1u);   // the row checking in now
}

TEST(PeerIdentTest, AnotherSecretClaimingAnOwnedIdIsNotPaid) {
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "owner", NOW - 90 * DAY, NOW - DAY),
        row("/ip4/6.6.6.6/tcp/4001/p2p/" + ID_A, "thief", NOW - DAY, NOW),
        row("/ip4/3.3.3.3/tcp/4001/p2p/" + ID_B, "other", NOW - 5 * DAY, NOW),
    };
    auto pay = payableRows(rows, NOW);
    ASSERT_EQ(pay.size(), 2u);
    for (size_t i: pay) EXPECT_NE(rows[i].secret, "thief");
}

TEST(PeerIdentTest, IneligibleRowsStillDecideOwnership) {
    // The owner's only row is failing verification right now; the thief's row
    // passes. The thief still isn't paid.
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "owner", NOW - 90 * DAY, NOW - DAY, false),
        row("/ip4/6.6.6.6/tcp/4001/p2p/" + ID_A, "thief", NOW - DAY, NOW, true),
    };
    EXPECT_TRUE(payableRows(rows, NOW).empty());
}

TEST(PeerIdentTest, AnIdAbandonedForThirtyDaysCanBeClaimedAgain) {
    // A reinstall that lost config.cfg comes back with a new secret.
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "old", NOW - 200 * DAY, NOW - 40 * DAY, false),
        row("/ip4/2.2.2.2/tcp/4001/p2p/" + ID_A, "new", NOW - DAY, NOW),
    };
    auto pay = payableRows(rows, NOW);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(rows[pay[0]].secret, "new");
    EXPECT_EQ(ownerSecrets(rows, NOW - OWNER_WINDOW_SECONDS)[ID_A], "new");
}

TEST(PeerIdentTest, LegacyOwnerWithoutASecretAcceptsAny) {
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "", NOW - 90 * DAY, NOW),
    };
    EXPECT_EQ(payableRows(rows, NOW).size(), 1u);
}

TEST(PeerIdentTest, AProofTakesTheIdBackFromASquatter) {
    // The squatter registered the id first; the real node proves its key later.
    std::vector<Row> rows = {
        row("/ip4/6.6.6.6/tcp/4001/p2p/" + ID_A, "thief", NOW - 20 * DAY, NOW),
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "owner", NOW - DAY, NOW),
    };
    EXPECT_EQ(ownerSecrets(rows, NOW - OWNER_WINDOW_SECONDS)[ID_A], "thief");
    rows[1].provenAt = NOW;
    EXPECT_EQ(ownerSecrets(rows, NOW - OWNER_WINDOW_SECONDS)[ID_A], "owner");
    auto pay = payableRows(rows, NOW);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(rows[pay[0]].secret, "owner");
}

TEST(PeerIdentTest, ProofRequiredExceptForGrandfatheredNodes) {
    ProofRule rule;
    rule.since = NOW - 5 * DAY;
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "old", NOW - 90 * DAY, NOW),   // registered before: grace
        row("/ip4/3.3.3.3/tcp/4001/p2p/" + ID_B, "new", NOW - DAY, NOW),        // registered after: must prove
    };
    auto pay = payableRows(rows, NOW, rule);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(rows[pay[0]].secret, "old");
    rows[1].provenAt = NOW;
    EXPECT_EQ(payableRows(rows, NOW, rule).size(), 2u);
    // grace over: the unproven old node is no longer paid
    EXPECT_EQ(payableRows(rows, rule.since + ProofRule::GRACE_SECONDS + 1, rule).size(), 1u);
}

TEST(PeerIdentTest, AProofCoversTheNodesOtherAddresses) {
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "s", NOW - 90 * DAY, NOW - DAY),
        row("/ip4/2.2.2.2/tcp/4001/p2p/" + ID_A, "s", NOW - DAY, NOW),
    };
    rows[0].provenAt = NOW - DAY;
    EXPECT_TRUE(isProven(rows, ID_A, "s"));
    EXPECT_FALSE(isProven(rows, ID_A, "other"));
    ProofRule rule;
    rule.since = NOW - 200 * DAY;   // nobody grandfathered
    ASSERT_EQ(payableRows(rows, NOW, rule).size(), 1u);
}

TEST(PeerIdentTest, GraceSurvivesAnIpChange) {
    // Registered before proof was required, router restarted after: the new
    // row's firstSeen is after `since`, but the node's is not.
    ProofRule rule;
    rule.since = NOW - 5 * DAY;
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "s", NOW - 90 * DAY, NOW - 2 * DAY, false),
        row("/ip4/2.2.2.2/tcp/4001/p2p/" + ID_A, "s", NOW - 2 * DAY, NOW),
    };
    auto pay = payableRows(rows, NOW, rule);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(pay[0], 1u);
    // ... but another secret's old row (gone long enough not to own the id)
    // lends nobody its age.
    rows[0].secret = "other";
    rows[0].lastSeen = NOW - 40 * DAY;
    EXPECT_EQ(ownerSecrets(rows, NOW - OWNER_WINDOW_SECONDS)[ID_A], "s");
    EXPECT_TRUE(payableRows(rows, NOW, rule).empty());
    // ... and the grace still ends on time.
    rows[0].secret = "s";
    rows[0].lastSeen = NOW - 2 * DAY;
    EXPECT_TRUE(payableRows(rows, rule.since + ProofRule::GRACE_SECONDS + 1, rule).empty());
}

TEST(PeerIdentTest, AProofOnTheOldAddressPaysTheNewOne) {
    // Proven at the old IP, a new row at the new IP (provenAt copied or not):
    // the node is proven either way and paid once, on the row checking in now.
    ProofRule rule;
    rule.since = NOW - 200 * DAY;
    std::vector<Row> rows = {
        row("/ip4/1.1.1.1/tcp/4001/p2p/" + ID_A, "s", NOW - 60 * DAY, NOW - DAY, false),
        row("/ip4/2.2.2.2/tcp/4001/p2p/" + ID_A, "s", NOW - DAY, NOW),
    };
    rows[0].provenAt = NOW - 50 * DAY;
    auto pay = payableRows(rows, NOW, rule);
    ASSERT_EQ(pay.size(), 1u);
    EXPECT_EQ(pay[0], 1u);
    // Once the proven row is out of the window it is not passed in any more
    // (getPlanNodes reads 30 days), and the node must prove again.
    rows.erase(rows.begin());
    EXPECT_TRUE(payableRows(rows, NOW, rule).empty());
}

TEST(PeerIdentTest, PayableRowsMatchesTheReferenceOnABigTable) {
    // The O(n log n) payableRows against a direct transcription of the old
    // O(n^2) rule, over a table with many ids, secrets, addresses and proofs.
    auto reference = [](const std::vector<Row>& rows, int64_t now, ProofRule proof) {
        auto owners = ownerSecrets(rows, now - OWNER_WINDOW_SECONDS);
        std::map<std::string, size_t> best;
        for (size_t i = 0; i < rows.size(); i++) {
            const Row& r = rows[i];
            if (!r.eligible) continue;
            std::string id = extractPeerId(r.peerId);
            auto own = owners.find(id);
            if (own != owners.end() && !own->second.empty() && own->second != r.secret) continue;
            int64_t first = r.firstSeen;
            for (const auto& o: rows)
                if (extractPeerId(o.peerId) == id && o.secret == r.secret && o.firstSeen < first) first = o.firstSeen;
            if (!proof.unprovenMayBePaid(first, now) && !isProven(rows, id, r.secret)) continue;
            auto it = best.find(id);
            if (it == best.end() || r.lastSeen > rows[it->second].lastSeen) best[id] = i;
        }
        std::vector<size_t> out;
        for (const auto& kv: best) out.push_back(kv.second);
        return out;
    };
    const char* B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    uint64_t seed = 12345;
    auto rnd = [&seed](uint64_t n) { seed = seed * 6364136223846793005ULL + 1442695040888963407ULL; return (seed >> 33) % n; };
    std::vector<std::string> ids;
    for (int k = 0; k < 40; k++) {
        std::string id = "12D3KooW";
        while (id.size() < 52) id += B58[rnd(58)];
        ids.push_back(id);
    }
    std::vector<Row> rows;
    for (int k = 0; k < 600; k++) {
        std::string ip = std::to_string(1 + rnd(250)) + "." + std::to_string(rnd(250)) + ".0." + std::to_string(k % 250);
        Row r = row("/ip4/" + ip + "/tcp/4001/p2p/" + ids[rnd(ids.size())], "s" + std::to_string(rnd(3)),
                    NOW - (int64_t) rnd(120) * DAY, NOW - (int64_t) rnd(45) * DAY, rnd(4) != 0);
        if (r.secret == "s2") r.secret = "";
        if (r.firstSeen > r.lastSeen) std::swap(r.firstSeen, r.lastSeen);
        if (rnd(6) == 0) r.provenAt = r.lastSeen;
        rows.push_back(r);
    }
    for (int64_t since: {(int64_t) 0, NOW - 10 * DAY, NOW - 60 * DAY}) {
        ProofRule rule;
        rule.since = since;
        EXPECT_EQ(payableRows(rows, NOW, rule), reference(rows, NOW, rule)) << "since=" << since;
    }
}

TEST(PeerIdentTest, PrivateRegistrationAddresses) {
    EXPECT_FALSE(advertisesPrivateAddress(ID_A));
    EXPECT_FALSE(advertisesPrivateAddress("/ip4/101.103.5.19/tcp/4001/p2p/" + ID_A));
    EXPECT_FALSE(advertisesPrivateAddress("/ip6/2a01:4f8::1/udp/4001/quic-v1/p2p/" + ID_A));
    EXPECT_FALSE(advertisesPrivateAddress("/dns4/node.example.org/tcp/4001/p2p/" + ID_A));
    EXPECT_FALSE(advertisesPrivateAddress("/ip4/5.6.7.8/tcp/4001/p2p/" + ID_B + "/p2p-circuit/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/192.168.1.1/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/127.0.0.1/tcp/5001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/10.0.0.8/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/172.20.0.2/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/169.254.169.254/tcp/80/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/0.0.0.0/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/100.64.1.1/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/1.2.3/tcp/4001/p2p/" + ID_A));          // not an address
    EXPECT_TRUE(advertisesPrivateAddress("/ip6/::1/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip6/fe80::1/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip6/fd00::5/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/ip6/::ffff:192.168.1.1/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/dns4/localhost/tcp/4001/p2p/" + ID_A));
    EXPECT_TRUE(advertisesPrivateAddress("/dns/intranet/tcp/4001/p2p/" + ID_A));
    // a public relay hop in front doesn't launder a private one behind it
    EXPECT_TRUE(advertisesPrivateAddress("/ip4/5.6.7.8/tcp/4001/p2p/" + ID_B + "/p2p-circuit/ip4/10.0.0.1/tcp/1/p2p/" + ID_A));
}

TEST(PeerIdentTest, RateLimitKeys) {
    EXPECT_EQ(rateLimitKey("1.2.3.4"), "1.2.3.4");
    EXPECT_EQ(rateLimitKey("::ffff:1.2.3.4"), "1.2.3.4");
    // one /64, however the host part varies or is written
    EXPECT_EQ(rateLimitKey("2001:db8:aa:bb::1"), "2001:db8:aa:bb::/64");
    EXPECT_EQ(rateLimitKey("2001:0DB8:00aa:00bb:1:2:3:4"), "2001:db8:aa:bb::/64");
    EXPECT_EQ(rateLimitKey("2001:db8::1"), "2001:db8:0:0::/64");
    EXPECT_NE(rateLimitKey("2001:db8:aa:bc::1"), rateLimitKey("2001:db8:aa:bb::1"));
    EXPECT_EQ(rateLimitKey(""), "");
}

TEST(PeerIdentTest, IdentityMessageAndSignatureShape) {
    EXPECT_EQ(identityMessage("abc", "def"), "digiasset-pool-identity:abc:def");
    EXPECT_TRUE(isPlausibleSignature("u90-zRShz4IWd0uqgw75XeNZ8ok96QYRHSfvnkbsZekb6vg9peS33p9RNdxbnyGU1XriE_RggF6XFZt07K3j_Aw"));
    EXPECT_FALSE(isPlausibleSignature("90-zRShz4IWd0uqgw75XeNZ8ok96QYRHSfvnkbsZekb6vg"));    // no multibase prefix
    EXPECT_FALSE(isPlausibleSignature("u90&key=evil&x=zRShz4IWd0uqgw75XeNZ8ok96QY"));        // URL injection
}
