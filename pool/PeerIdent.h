//
// PeerIdent.h - who a registered node is, and what the pool will accept from it.
//
// A node registers under the string its client sends as "peerId", which is a
// full multiaddr (/ip4/<ip>/tcp/4001/p2p/<id>) or a bare libp2p id. The pool
// keys its nodes table on that string, so ONE node is several rows over time:
// a router restart changes the IP, and the next keepalive makes a new row.
// The IDENTITY of a row is the bare libp2p id at the end of it.
//
// Header-only and free of pool state so the unit tests can include it (see
// tests/PeerIdentTest.cpp), the same way StoragePlan.h and PayoutMath.h are.
//

#ifndef DIGIASSET_POOL_PEERIDENT_H
#define DIGIASSET_POOL_PEERIDENT_H

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace PeerIdent {

    // The bare libp2p id from a bare id or a /p2p/<id>[/...] multiaddr. The LAST
    // /p2p/ segment is the node itself (a relay address has the relay's id first).
    inline std::string extractPeerId(const std::string& s) {
        size_t p = s.rfind("/p2p/");
        std::string id = (p == std::string::npos) ? s : s.substr(p + 5);
        size_t slash = id.find('/');
        if (slash != std::string::npos) id = id.substr(0, slash);
        return id;
    }

    // A bare libp2p id as kubo prints it: base58btc, 46 chars for an RSA key
    // ("Qm..."), 52 for ed25519 ("12D3KooW..."), 53 for secp256k1 ("16Uiu2...").
    inline bool isValidPeerId(const std::string& id) {
        static const char* B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
        bool shape = (id.size() == 46 && id.rfind("Qm", 0) == 0) ||
                     (id.size() == 52 && id.rfind("12D3KooW", 0) == 0) ||
                     (id.size() == 53 && id.rfind("16Uiu2", 0) == 0);
        if (!shape) return false;
        for (char c: id)
            if (!std::strchr(B58, c)) return false;
        return true;
    }

    // What the pool accepts as a node's "peerId" at registration: a bare id, or
    // a multiaddr of plain path characters ending in /p2p/<valid id>. Anything
    // else (an id buried mid-string, JSON, spaces, a megabyte of text) is refused,
    // so every row has exactly one identity and the verifier can match it exactly.
    inline bool isValidRegistration(const std::string& s) {
        if (s.empty() || s.size() > 300) return false;
        if (s[0] != '/') return isValidPeerId(s);
        for (char c: s) {
            bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                      c == '/' || c == '.' || c == ':' || c == '-' || c == '_';
            if (!ok) return false;
        }
        size_t p = s.rfind("/p2p/");
        if (p == std::string::npos) return false;
        return isValidPeerId(s.substr(p + 5));   // must END in the id, nothing after it
    }

    // A payout address the pool is willing to store: DigiByte legacy (D...),
    // script (S... or the old 3...), or bech32/bech32m (dgb1q... / dgb1p...).
    // A shape check only; the payout run still asks Core's validateaddress
    // before any money moves.
    inline bool isPlausiblePayoutAddress(const std::string& a) {
        if (a.size() < 26 || a.size() > 90) return false;
        for (char c: a)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
        if (a.rfind("dgb1", 0) == 0) return true;
        return (a[0] == 'D' || a[0] == 'S' || a[0] == '3') && a.size() <= 35;
    }

    // Compare two secrets without stopping at the first differing byte, so the
    // reply time doesn't tell an attacker how much of a token they have right.
    inline bool constTimeEquals(const std::string& a, const std::string& b) {
        unsigned char diff = (unsigned char) (a.size() != b.size());
        size_t n = a.size() < b.size() ? a.size() : b.size();
        for (size_t i = 0; i < n; i++) diff |= (unsigned char) (a[i] ^ b[i]);
        return diff == 0;
    }

    // A pool URL the pool may fetch on someone else's say-so (POST /peer/announce,
    // gossiped /peer/list entries). http(s) only, a real host name or public IP,
    // never loopback/LAN/link-local or a URL with credentials, so an announcement
    // can't point the pool at its own kubo API, Core RPC or the operator's LAN.
    inline bool isSafePoolUrl(const std::string& url) {
        if (url.size() > 200) return false;
        std::string rest;
        if (url.rfind("https://", 0) == 0) rest = url.substr(8);
        else if (url.rfind("http://", 0) == 0) rest = url.substr(7);
        else return false;
        std::string host = rest.substr(0, rest.find_first_of("/?#"));
        if (host.empty() || host.find('@') != std::string::npos) return false;
        if (host[0] == '[') return false;   // IPv6 literal: no pool announces one
        size_t colon = host.find(':');
        if (colon != std::string::npos) host = host.substr(0, colon);
        std::string lc;
        for (char c: host) {
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
            if (!ok) return false;
            lc += (char) ((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        }
        if (lc == "localhost" || lc.find('.') == std::string::npos) return false;
        if (lc.size() > 10 && lc.compare(lc.size() - 10, 10, ".localhost") == 0) return false;
        // Dotted-quad: refuse the private, loopback, link-local and unspecified ranges.
        int o[4] = {0, 0, 0, 0}, n = 0;
        bool numeric = true;
        for (char c: lc) {
            if (c == '.') { if (++n > 3) { numeric = false; break; } }
            else if (c >= '0' && c <= '9') { o[n] = o[n] * 10 + (c - '0'); if (o[n] > 255) { numeric = false; break; } }
            else { numeric = false; break; }
        }
        if (numeric && n == 3) {
            if (o[0] == 0 || o[0] == 10 || o[0] == 127) return false;
            if (o[0] == 169 && o[1] == 254) return false;
            if (o[0] == 172 && o[1] >= 16 && o[1] <= 31) return false;
            if (o[0] == 192 && o[1] == 168) return false;
            if (o[0] == 100 && o[1] >= 64 && o[1] <= 127) return false;   // carrier-grade NAT
        }
        return true;
    }

    // One registration row, as identity dedup needs it.
    struct Row {
        std::string peerId;     // the row key (multiaddr or bare id)
        std::string secret;     // the secret bound to the row
        int64_t firstSeen = 0;
        int64_t lastSeen = 0;
        int64_t provenAt = 0;   // when this secret proved it holds the id's key (0 = never)
        bool eligible = false;  // passes the payout gate (seen, verified, few failures)
    };

    // The message a node signs with its IPFS key to prove it IS that node: the
    // pool's one-time nonce, bound to the secret it will register under (by
    // hash, so the secret itself never travels in the signed text). kubo
    // prefixes "libp2p-key signed message:" before signing, so the signature
    // can't be replayed as anything else.
    inline std::string identityMessage(const std::string& nonce, const std::string& secretSha256Hex) {
        return "digiasset-pool-identity:" + nonce + ":" + secretSha256Hex;
    }

    // A multibase signature as kubo returns it (base64url, 'u' prefix).
    inline bool isPlausibleSignature(const std::string& s) {
        if (s.size() < 20 || s.size() > 200 || s[0] != 'u') return false;
        for (char c: s)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
                return false;
        return true;
    }

    // Which rows may be paid before they have proven their identity. Nodes
    // registered before the pool started asking for proof (`since`) keep being
    // paid for GRACE_SECONDS while they update; everyone else must prove.
    // since = 0 turns the requirement off.
    struct ProofRule {
        int64_t since = 0;
        static const int64_t GRACE_SECONDS = 30LL * 24 * 60 * 60;
        bool unprovenMayBePaid(const Row& r, int64_t now) const {
            if (since == 0) return true;
            return r.firstSeen < since && now < since + GRACE_SECONDS;
        }
    };

    // How long a claim on an identity lasts after its rows stop checking in. A
    // node that comes back after this (say a reinstall that lost config.cfg and
    // with it the secret) can register its id again instead of being locked out.
    const int64_t OWNER_WINDOW_SECONDS = 30LL * 24 * 60 * 60;

    // The secret that owns each identity, among rows seen since `since`:
    //   - a secret that PROVED it holds the id's key (the latest proof wins), else
    //   - the one on the identity's OLDEST row.
    // A row for the same id with a different secret is someone else claiming
    // the node, and is never paid or allowed in. A proof overrides any earlier
    // claim, so the real node can always take its id back from a squatter.
    // Empty = an unproven owner row from before secrets existed (any secret is
    // accepted for it, as before). An id with no recent row has no owner.
    inline std::map<std::string, std::string> ownerSecrets(const std::vector<Row>& rows, int64_t since) {
        std::map<std::string, std::pair<int64_t, std::string>> oldest, proven;
        for (const auto& r: rows) {
            if (r.lastSeen < since) continue;
            std::string id = extractPeerId(r.peerId);
            auto it = oldest.find(id);
            if (it == oldest.end() || r.firstSeen < it->second.first)
                oldest[id] = {r.firstSeen, r.secret};
            if (r.provenAt > 0) {
                auto pt = proven.find(id);
                if (pt == proven.end() || r.provenAt > pt->second.first) proven[id] = {r.provenAt, r.secret};
            }
        }
        std::map<std::string, std::string> out;
        for (const auto& kv: oldest) out[kv.first] = kv.second.second;
        for (const auto& kv: proven) out[kv.first] = kv.second.second;
        return out;
    }

    // Has this identity been proven by this secret (on any of its rows)?
    inline bool isProven(const std::vector<Row>& rows, const std::string& id, const std::string& secret) {
        for (const auto& r: rows)
            if (r.provenAt > 0 && extractPeerId(r.peerId) == id && constTimeEquals(r.secret, secret)) return true;
        return false;
    }

    // The rows to pay: at most ONE per identity, the most recently seen eligible
    // row held by the identity's owner. Without this a node whose IP changed was
    // paid twice for up to a week (the old row keeps passing on DHT provider
    // records), and a squatter's row for someone else's id was paid at all.
    // Returns indexes into `rows`.
    inline std::vector<size_t> payableRows(const std::vector<Row>& rows, int64_t now, ProofRule proof = ProofRule()) {
        auto owners = ownerSecrets(rows, now - OWNER_WINDOW_SECONDS);
        std::map<std::string, size_t> best;
        for (size_t i = 0; i < rows.size(); i++) {
            const Row& r = rows[i];
            if (!r.eligible) continue;
            std::string id = extractPeerId(r.peerId);
            auto own = owners.find(id);
            if (own != owners.end() && !own->second.empty() && !constTimeEquals(own->second, r.secret)) continue;
            if (!proof.unprovenMayBePaid(r, now) && !isProven(rows, id, r.secret)) continue;
            auto it = best.find(id);
            if (it == best.end() || r.lastSeen > rows[it->second].lastSeen) best[id] = i;
        }
        std::vector<size_t> out;
        for (const auto& kv: best) out.push_back(kv.second);
        return out;
    }
}

#endif // DIGIASSET_POOL_PEERIDENT_H
