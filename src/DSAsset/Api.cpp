// DSAsset/Api.cpp - see Api.h.
//
// Data sources, kept separate on purpose (DSIP-0001 §4):
//   - native facts (transactions, scripts, atom values, spent state, active chain) come from
//     DigiByte Core and from parsing the actual bytes (DSAsset/RawTx); Core's JSON amounts are
//     only ever compared exactly (DSAsset/ExactJson + checked::parseDecimalAtoms), never as a
//     double (REV-09);
//   - DigiAsset facts come only from a read-only committed snapshot of chain.db
//     (DSAsset/Snapshot), checked against the complete committed anchor (REV-08);
//   - an output is DA_ELIGIBLE only if the transaction that created it, and every ancestor back
//     to the issuance, is re-decoded by the existing decoder (decodeCandidate, with each
//     ancestor's own verified block height and time) as a plain v3 profile transfer that agrees
//     with the indexed rows (REV-07).  No second codec: the historical decoder is the only one.
//   - all arithmetic on atoms and asset quantities is checked (DSAsset/Checked.h, REV-05).
#include "DSAsset/Api.h"
#include "AppMain.h"
#include "AssetWallet.h"
#include "BitIO.h"
#include "DSAsset/Checked.h"
#include "DSAsset/ExactJson.h"
#include "DSAsset/NetworkProfile.h"
#include "DSAsset/RawTx.h"
#include "DSAsset/Snapshot.h"
#include "Database.h"
#include "DigiAsset.h"
#include "DigiAssetConstants.h"
#include "DigiAssetRules.h"
#include "DigiByteCore.h"
#include "DigiByteCore_Exception.h"
#include "DigiByteTransaction.h"
#include "KYC.h"
#include "crypto/SHA256.h"
#include "serialize.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <jsoncpp/json/reader.h>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#ifndef DSASSET_DECODER_COMMIT
#define DSASSET_DECODER_COMMIT "unknown"
#endif

namespace DSAsset {

    std::string decoderCommit() {
        return DSASSET_DECODER_COMMIT;
    }

    namespace {
        std::atomic<bool> g_fullHistory{false}; //Phase 03.1 full-history verification profile
    }

    bool setVerificationProfile(const std::string& name, std::string& why) {
        if (name.empty() || (name == "standard")) {
            g_fullHistory.store(false);
            return true;
        }
        if (name == "fullhistory") {
            g_fullHistory.store(true);
            return true;
        }
        why = "unknown verification profile '" + name + "' (standard or fullhistory)";
        return false;
    }

    bool fullHistoryProfile() {
        return g_fullHistory.load();
    }

    std::string anchorId(const AnchorFields& f) {
        //length-prefixed fields: no separator inside a field can make two anchors collide
        std::string canonical = "dsasset-anchor/2";
        for (const std::string* v: {&f.networkGenesis, &f.height, &f.hash, &f.generation, &f.dbInstanceId, &f.schemaVersion,
                                    &f.decoderSemantics, &f.decoderCommit, &f.indexedDecoderCommits}) {
            canonical += "|" + std::to_string(v->size()) + ":" + *v;
        }
        SHA256 sha;
        sha.update(canonical);
        return SHA256::toString(sha.digest());
    }

    namespace {
        //type -> {receive, spend} enabled experimentally; written once before the listener starts
        std::mutex g_experimentalMutex;
        std::map<std::string, std::pair<bool, bool>> g_experimental;
    } // namespace

    std::map<std::string, ScriptCapability> scriptCapabilities() {
        //"proven" means native regtest evidence of the full asset path (DigiScript Phase 02 /
        //02.1: P2WPKH and P2PKH receive and spend).  Everything else is only recognized unless a
        //regtest lab enables its asset path experimentally (Phase 03), one type and path at a time.
        std::map<std::string, ScriptCapability> m = {
                {"pubkeyhash", {true, true, true, true, true, false, false}},
                {"witness_v0_keyhash", {true, true, true, true, true, false, false}},
                {"scripthash", {true, true, true, false, false, false, false}},
                {"witness_v0_scripthash", {true, true, true, false, false, false, false}},
                {"witness_v1_taproot", {true, true, true, false, false, false, false}}};
        std::lock_guard<std::mutex> lock(g_experimentalMutex);
        for (const auto& kv: g_experimental) {
            ScriptCapability& c = m.at(kv.first);
            c.assetOutputs = c.assetOutputs || kv.second.first;
            c.assetInputs = c.assetInputs || kv.second.second;
            c.experimental = true;
        }
        return m;
    }

    bool setExperimentalAssetScripts(const std::string& spec, std::string& why) {
        std::map<std::string, std::pair<bool, bool>> wanted;
        if (spec.empty()) {
            //no experimental path: the proven matrix only (also clears an earlier setting)
            std::lock_guard<std::mutex> lock(g_experimentalMutex);
            g_experimental.clear();
            return true;
        }
        if (activeProfile().name != "regtest") {
            why = "dsassetexperimentalassetscripts is honoured on the regtest profile only";
            return false;
        }
        std::map<std::string, ScriptCapability> base = scriptCapabilities();
        size_t start = 0;
        while (start <= spec.size()) {
            size_t comma = spec.find(',', start);
            std::string token = spec.substr(start, (comma == std::string::npos) ? std::string::npos : comma - start);
            start = (comma == std::string::npos) ? spec.size() + 1 : comma + 1;
            if (token.empty()) continue;
            std::string type = token;
            std::string path = "both";
            size_t colon = token.find(':');
            if (colon != std::string::npos) {
                type = token.substr(0, colon);
                path = token.substr(colon + 1);
            }
            auto it = base.find(type);
            if (it == base.end()) {
                why = "unknown script type " + type;
                return false;
            }
            if (it->second.assetInputs && it->second.assetOutputs && !it->second.experimental) {
                why = type + " already has a proven asset path";
                return false;
            }
            if ((path != "both") && (path != "receive") && (path != "spend")) {
                why = "unknown asset path " + path + " (receive, spend)";
                return false;
            }
            std::pair<bool, bool>& w = wanted[type];
            w.first = w.first || (path == "both") || (path == "receive");
            w.second = w.second || (path == "both") || (path == "spend");
        }
        std::lock_guard<std::mutex> lock(g_experimentalMutex);
        g_experimental = wanted;
        return true;
    }

    namespace {

        /*
         * ---------- small helpers ----------
         */
        struct Diag {
            std::string code;
            std::string message;
            int index = -1; //input or output position, -1 for the whole request
        };

        Json::Value diagJson(const Diag& d) {
            Json::Value j(Json::objectValue);
            j["code"] = d.code;
            j["message"] = d.message;
            if (d.index >= 0) j["index"] = d.index;
            return j;
        }

        Json::Value diagsJson(const std::vector<Diag>& diags) {
            Json::Value a(Json::arrayValue);
            for (const Diag& d: diags) a.append(diagJson(d));
            return a;
        }

        std::string u64s(uint64_t v) { return std::to_string(v); }

        DigiByteCore* core() {
            try {
                return AppMain::GetInstance()->getDigiByteCore();
            } catch (...) {
                throw ApiError(ERR_UNAVAILABLE, "NODE_UNAVAILABLE", "DigiByte Core connection is not loaded");
            }
        }

        std::string dbFile() {
            try {
                return AppMain::GetInstance()->getDatabase()->getFileName();
            } catch (...) {
                throw ApiError(ERR_UNAVAILABLE, "NODE_UNAVAILABLE", "database is not loaded");
            }
        }

        //every DigiByte Core method this API may call: read-only, no wallet (the builder's
        //createrawtransaction, also wallet-free, is the only other Core call on this path)
        bool coreMethodAllowed(const std::string& method) {
            static const std::set<std::string> allowed = {"getblockchaininfo", "getblockhash", "getblockheader", "getrawtransaction",
                                                          "gettxout", "decoderawtransaction", "validateaddress", "getnetworkinfo",
                                                          "getindexinfo"}; //Phase 03.1: full-history profile (read only)
            return allowed.count(method) != 0;
        }

        Json::Value coreCall(const std::string& method, const Json::Value& params) {
            if (!coreMethodAllowed(method)) throw ApiError(ERR_UNAVAILABLE, "INTERNAL_ERROR", "Core method " + method + " is not allowed");
            return core()->sendcommand(method, params);
        }

        //the same call, with Core's answer also available losslessly (exact amount literals)
        struct CoreExact {
            Json::Value json;
            ExactJson exact;
        };

        CoreExact coreCallExact(const std::string& method, const Json::Value& params) {
            if (!coreMethodAllowed(method)) throw ApiError(ERR_UNAVAILABLE, "INTERNAL_ERROR", "Core method " + method + " is not allowed");
            std::string raw = core()->sendcommandRaw(method, params);
            CoreExact out;
            Json::Value root;
            Json::Reader reader;
            if (!reader.parse(raw, root) || !root.isObject()) throw ApiError(ERR_UNAVAILABLE, "NODE_UNAVAILABLE", "unparsable answer from DigiByte Core");
            out.json = root["result"];
            try {
                ExactJson e = parseExactJson(raw);
                const ExactJson* r = e.get("result");
                if (r == nullptr) throw ExactJsonError("no result member");
                out.exact = *r;
            } catch (const ExactJsonError& e) {
                throw ApiError(ERR_UNAVAILABLE, "NODE_UNAVAILABLE", std::string("DigiByte Core answer is not exact JSON: ") + e.what());
            }
            return out;
        }

        Json::Value args() { return Json::Value(Json::arrayValue); }

        //exact comparison of a Core JSON amount literal with atoms from the bytes (REV-09)
        bool exactAmountEquals(const ExactJson* v, uint64_t atoms) {
            if ((v == nullptr) || (v->kind != ExactJson::Kind::Number)) return false;
            uint64_t parsed = 0;
            return checked::parseDecimalAtoms(v->text, parsed) && (parsed == atoms);
        }

        //Core's DigiDollar marker: low 16 bits of the version are 0x0770
        //(DigiByte v9.26.7 src/consensus/digidollar.cpp)
        bool isDigiDollarVersion(int32_t version) {
            return (static_cast<uint32_t>(version) & 0xFFFFu) == 0x0770u;
        }

        //REV-10: recognized (single address, DGB only) versus proven for DigiAssets
        bool recognizedScriptType(const std::string& type) {
            return scriptCapabilities().count(type) != 0;
        }

        //REV-10 / Phase 03: receiving and spending assets are enabled separately per script type
        bool assetOutputType(const std::string& type) {
            std::map<std::string, ScriptCapability> m = scriptCapabilities();
            auto it = m.find(type);
            return (it != m.end()) && it->second.assetOutputs;
        }

        bool assetInputType(const std::string& type) {
            std::map<std::string, ScriptCapability> m = scriptCapabilities();
            auto it = m.find(type);
            return (it != m.end()) && it->second.assetInputs;
        }

        //P02-D01: the shared normalizer; strict callers refuse ambiguous or malformed shapes
        bool strictAddresses(const Json::Value& spk, std::vector<std::string>& out, std::string& why) {
            DigiByteCore::AddressShape shape = DigiByteCore::normalizeScriptPubKeyAddresses(spk, out);
            if (shape == DigiByteCore::AddressShape::CONFLICT) {
                why = "Core reports conflicting singular and plural addresses";
                return false;
            }
            if (shape == DigiByteCore::AddressShape::MALFORMED) {
                why = "Core's scriptPubKey address fields are malformed";
                return false;
            }
            return true;
        }

        //regtest-only test seam (DigiScript Phase 02.1, REV-06): a file "dsasset-test-pause-ms" in
        //the working directory holds a delay inserted after a request's reads and before its
        //consistency re-check, so a test can move the chain under a request.  Never honoured on
        //any other network profile.
        void testPause() {
            if (activeProfile().name != "regtest") return;
            std::ifstream f("dsasset-test-pause-ms");
            unsigned int ms = 0;
            if (!(f >> ms)) return;
            if (ms > 10000) ms = 10000;
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }

        /*
         * ---------- request validation ----------
         */
        const Json::Value& singleObject(const Json::Value& params) {
            if (!params.isArray() || (params.size() != 1) || !params[0].isObject()) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "params must be an array holding exactly one object");
            }
            return params[0];
        }

        void requireKeys(const Json::Value& o, const std::vector<std::string>& required,
                         const std::vector<std::string>& optional, const std::string& where) {
            if (!o.isObject()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " must be an object");
            std::set<std::string> allowed(required.begin(), required.end());
            allowed.insert(optional.begin(), optional.end());
            for (const std::string& name: o.getMemberNames()) {
                if (allowed.count(name) == 0) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ": unknown key '" + name + "'");
            }
            for (const std::string& name: required) {
                if (!o.isMember(name)) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ": missing key '" + name + "'");
            }
        }

        std::string hex64(const Json::Value& v, const std::string& what) {
            if (!v.isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be a string");
            std::string s = v.asString();
            if ((s.size() != 64) || !isLowerHex(s)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be 64 lowercase hex characters");
            }
            return s;
        }

        //canonical decimal string: "0" or no leading zero, at most 20 digits, <= max
        uint64_t decimalString(const Json::Value& v, const std::string& what, uint64_t max) {
            if (!v.isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be a canonical decimal string");
            std::string s = v.asString();
            bool ok = !s.empty() && (s.size() <= 20) && ((s == "0") || (s[0] != '0'));
            for (char c: s) ok = ok && (c >= '0') && (c <= '9');
            if (!ok) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be a canonical decimal string");
            uint64_t out = 0;
            for (char c: s) {
                if (!checked::mul(out, 10, out) || !checked::add(out, static_cast<uint64_t>(c - '0'), out)) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " is out of range");
                }
            }
            if (out > max) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " is out of range");
            return out;
        }

        uint32_t voutValue(const Json::Value& v, const std::string& what) {
            //integers only: 1.0, true, "1" are all refused
            if ((v.type() != Json::intValue) && (v.type() != Json::uintValue)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be a JSON integer");
            }
            if (!v.isUInt() || (v.asUInt() > 65535)) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " is out of range (0-65535)");
            return v.asUInt();
        }

        std::string boundedToken(const Json::Value& v, const std::string& what, size_t maxLen) {
            if (!v.isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be a string");
            std::string s = v.asString();
            if (s.empty() || (s.size() > maxLen)) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " has an invalid length");
            for (char c: s) {
                if (!isalnum(static_cast<unsigned char>(c))) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be alphanumeric");
            }
            return s;
        }

        struct Outpoint {
            std::string txid;
            uint32_t vout = 0;
            bool operator<(const Outpoint& o) const { return (txid < o.txid) || ((txid == o.txid) && (vout < o.vout)); }
        };

        std::vector<Outpoint> outpointList(const Json::Value& v, const std::string& what) {
            if (!v.isArray()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must be an array");
            if ((v.size() == 0) || (v.size() > MAX_OUTPOINTS)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " must hold 1-" + std::to_string(MAX_OUTPOINTS) + " outpoints");
            }
            std::vector<Outpoint> out;
            std::set<Outpoint> seen;
            for (Json::ArrayIndex i = 0; i < v.size(); i++) {
                std::string where = what + "[" + std::to_string(i) + "]";
                requireKeys(v[i], {"txid", "vout"}, {}, where);
                Outpoint o{hex64(v[i]["txid"], where + ".txid"), voutValue(v[i]["vout"], where + ".vout")};
                if (!seen.insert(o).second) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " duplicates an earlier outpoint");
                out.push_back(o);
            }
            return out;
        }

        /*
         * ---------- chain and index state ----------
         */
        struct ChainState {
            std::string chain;
            std::string genesis;
            uint64_t tipHeight = 0;
            std::string tipHash;
        };

        ChainState chainState() {
            ChainState c;
            Json::Value info = coreCall("getblockchaininfo", args());
            c.chain = info["chain"].asString();
            c.tipHeight = info["blocks"].asUInt64();
            c.tipHash = info["bestblockhash"].asString();
            Json::Value p = args();
            p.append(0);
            c.genesis = coreCall("getblockhash", p).asString();
            return c;
        }

        std::string coreHashAt(uint64_t height) {
            Json::Value p = args();
            p.append(static_cast<Json::UInt64>(height));
            try {
                return coreCall("getblockhash", p).asString();
            } catch (const DigiByteException&) {
                return "";
            }
        }

        //everything that identifies what the index is and what decoded it (REV-08)
        struct IndexIdentity {
            std::string profile;
            std::string genesis;
            std::string schema;
            std::string instance;
            std::string semantics;
            std::string indexedCommits;
            std::string boundAtHeight;
        };

        IndexIdentity readIdentity(Snapshot& s) {
            std::map<std::string, std::string> m = s.identity();
            IndexIdentity i;
            i.profile = m["profile"];
            i.genesis = m["genesis"];
            i.schema = m["schema"];
            i.instance = m["instance"];
            i.semantics = m["decoderSemantics"];
            i.indexedCommits = m["indexedDecoderCommits"];
            i.boundAtHeight = m["boundAtHeight"];
            return i;
        }

        //"" if the index may be used by this binary, else the diagnostic
        std::string identityProblem(const IndexIdentity& id, std::string& why) {
            if (id.schema != SCHEMA_VERSION) {
                why = "chain.db identity schema is " + (id.schema.empty() ? std::string("missing") : id.schema) + ", this binary requires " + SCHEMA_VERSION;
                return "SCHEMA_MISMATCH";
            }
            if (id.instance.size() != 32 || !isLowerHex(id.instance)) {
                why = "chain.db has no database instance identity";
                return "SCHEMA_MISMATCH";
            }
            if (id.semantics != DECODER_SEMANTICS) {
                why = "chain.db was indexed with decoder semantics " + id.semantics + ", this binary decodes as " + DECODER_SEMANTICS +
                      "; rebuild the index";
                return "DECODER_MISMATCH";
            }
            return "";
        }

        //apiVersion + networkGenesis + profile + DB identity; returns the live chain state
        ChainState checkNetwork(const Json::Value& o, Snapshot& s) {
            if (!o["apiVersion"].isString() || (o["apiVersion"].asString() != API_VERSION)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", std::string("apiVersion must be \"") + API_VERSION + "\"");
            }
            std::string expected = hex64(o["networkGenesis"], "networkGenesis");
            NetworkProfile profile = activeProfile();
            if (!profile.apiSupported) {
                throw ApiError(ERR_UNAVAILABLE, "CHAIN_MISMATCH", "the dsasset API is not enabled for network profile " + profile.name);
            }
            ChainState c = chainState();
            if ((c.genesis != profile.genesis) || (c.chain != profile.coreChain)) {
                throw ApiError(ERR_REJECTED, "CHAIN_MISMATCH", "DigiByte Core now reports chain " + c.chain + " genesis " + c.genesis +
                                                                       ", not the profile this node started with");
            }
            if (expected != c.genesis) {
                throw ApiError(ERR_REJECTED, "CHAIN_MISMATCH", "networkGenesis does not match DigiByte Core (" + c.genesis + ")");
            }
            IndexIdentity id = readIdentity(s);
            if ((id.genesis != c.genesis) || (id.profile != profile.name)) {
                throw ApiError(ERR_REJECTED, "CHAIN_MISMATCH", "chain.db identity does not match the connected network");
            }
            return c;
        }

        //Phase 03.1 full-history profile: "" when the index is bound to the profile and never
        //pruned, and Core is unpruned with a synced transaction index; else the reason.  Facts go to
        //out.  An unreadable answer is a refusal, never an assumption.
        std::string fullHistoryProblem(Snapshot& s, Json::Value& out) {
            out["profile"] = "fullhistory";
            bool bound = s.flagInt(FULL_HISTORY_FLAG, 0) == 1;
            out["indexBound"] = bound;
            if (!bound) return "the index database is not bound to the full-history profile";
            for (const char* f: {"wasPrunedUTXOHistory", "wasPrunedExchangeHistory", "wasPrunedVoteHistory"}) {
                int64_t v = s.flagInt(f, -1);
                if (v > 0) {
                    out["indexPrunedBelow"] = Json::Value(u64s(static_cast<uint64_t>(v)));
                    return std::string("the index pruned history (") + f + " " + std::to_string(v) + ")";
                }
            }
            out["indexNeverPruned"] = true;
            try {
                Json::Value info = coreCall("getblockchaininfo", args());
                bool pruned = !info["pruned"].isBool() || info["pruned"].asBool();
                out["corePruned"] = pruned;
                if (pruned) return "DigiByte Core is pruned (or did not say it is not): historical blocks are not all available";
                Json::Value p = args();
                p.append("txindex");
                Json::Value idx = coreCall("getindexinfo", p);
                bool synced = idx.isObject() && idx.isMember("txindex") && idx["txindex"]["synced"].isBool() && idx["txindex"]["synced"].asBool();
                out["coreTxindexSynced"] = synced;
                if (!synced) return "DigiByte Core's transaction index (-txindex=1) is absent or not synced";
            } catch (const DigiByteException& e) {
                out["coreReadable"] = false;
                return "DigiByte Core's history state could not be read: " + e.getMessage();
            }
            return "";
        }

        //anchored methods additionally need an index this binary may vouch for
        void requireUsableIdentity(Snapshot& s) {
            std::string why;
            std::string code = identityProblem(readIdentity(s), why);
            if (!code.empty()) throw ApiError(ERR_UNAVAILABLE, code, why);
            if (g_fullHistory.load()) {
                Json::Value facts(Json::objectValue);
                std::string gap = fullHistoryProblem(s, facts);
                if (!gap.empty()) throw ApiError(ERR_UNAVAILABLE, "HISTORY_INCOMPLETE", "full-history verification profile: " + gap);
            }
        }

        //coverage (REV-06/07): every block fromHeight..toHeight was asset processed by this
        //database from the moment it was bound, and none of its history below prunedBelow is gone
        struct Coverage {
            bool verified = false;
            bool pruned = false;
            uint64_t prunedBelow = 0;
        };

        Coverage coverage(Snapshot& s, const Snapshot::Anchor& a) {
            Coverage c;
            IndexIdentity id = readIdentity(s);
            c.verified = a.committed && ((id.boundAtHeight == "1") || (id.boundAtHeight == "0"));
            uint64_t below = 0;
            c.pruned = s.prunedBelow(below);
            c.prunedBelow = below;
            return c;
        }

        //"" when the index holds complete, verified history for height; else the reason
        std::string historyGap(const Coverage& cov, const Snapshot::Anchor& a, uint64_t height) {
            if (!cov.verified) return "index coverage is not proven (the database was bound to this network after it had indexed blocks)";
            if (!a.committed || (height > a.height)) return "height " + u64s(height) + " is above the committed anchor";
            if (height < activeAssetStartHeight()) return "height " + u64s(height) + " is below the asset start height";
            if (cov.pruned && (height < cov.prunedBelow)) {
                return "the index pruned spent outputs and block rows below height " + u64s(cov.prunedBelow) +
                       "; history at height " + u64s(height) + " is incomplete";
            }
            return "";
        }

        Json::Value coverageJson(Snapshot& s, const Snapshot::Anchor& a) {
            Json::Value c(Json::objectValue);
            Coverage cov = coverage(s, a);
            IndexIdentity id = readIdentity(s);
            c["fromHeight"] = u64s(activeAssetStartHeight());
            c["toHeight"] = a.committed ? Json::Value(u64s(a.height)) : Json::Value(Json::nullValue);
            c["identityBoundAtHeight"] = id.boundAtHeight;
            c["verified"] = cov.verified;
            c["prunedBelowHeight"] = cov.pruned ? Json::Value(u64s(cov.prunedBelow)) : Json::Value(Json::nullValue);
            c["complete"] = cov.verified && !cov.pruned;
            c["verificationProfile"] = g_fullHistory.load() ? "fullhistory" : "standard";
            if (g_fullHistory.load()) {
                Json::Value facts(Json::objectValue);
                std::string gap = fullHistoryProblem(s, facts);
                facts["satisfied"] = gap.empty();
                if (!gap.empty()) facts["problem"] = gap;
                c["fullHistory"] = facts;
            }
            c["meaning"] = "every transaction in blocks fromHeight..toHeight has been asset processed and committed; "
                           "below prunedBelowHeight spent outputs and block rows were deleted, so history there is incomplete";
            return c;
        }

        AnchorFields anchorFields(const Snapshot::Anchor& a, const IndexIdentity& id, const std::string& genesis) {
            AnchorFields f;
            f.networkGenesis = genesis;
            f.height = a.committed ? u64s(a.height) : "";
            f.hash = a.committed ? a.hash : "";
            f.generation = u64s(a.generation);
            f.dbInstanceId = id.instance;
            f.schemaVersion = id.schema;
            f.decoderSemantics = id.semantics;
            f.decoderCommit = decoderCommit();
            f.indexedDecoderCommits = id.indexedCommits;
            return f;
        }

        //the complete anchor a client commits to (REV-08)
        Json::Value anchorJson(const Snapshot::Anchor& a, const IndexIdentity& id, const std::string& genesis) {
            AnchorFields f = anchorFields(a, id, genesis);
            Json::Value j(Json::objectValue);
            j["networkGenesis"] = f.networkGenesis;
            j["height"] = a.committed ? Json::Value(f.height) : Json::Value(Json::nullValue);
            j["hash"] = a.committed ? Json::Value(f.hash) : Json::Value(Json::nullValue);
            j["generation"] = f.generation;
            j["dbInstanceId"] = f.dbInstanceId;
            j["schemaVersion"] = f.schemaVersion;
            j["decoderSemantics"] = f.decoderSemantics;
            j["decoderCommit"] = f.decoderCommit;
            j["indexedDecoderCommits"] = f.indexedDecoderCommits;
            j["anchorId"] = anchorId(f);
            return j;
        }

        const std::vector<std::string>& anchorKeys() {
            static const std::vector<std::string> k = {"networkGenesis", "height", "hash", "generation", "dbInstanceId", "schemaVersion",
                                                       "decoderSemantics", "decoderCommit", "indexedDecoderCommits", "anchorId"};
            return k;
        }

        //the index must be exactly at Core's active tip, and the caller must name that complete anchor
        void requireAnchor(const Json::Value& callerAnchor, Snapshot& s, const Snapshot::Anchor& a, const ChainState& c) {
            requireKeys(callerAnchor, anchorKeys(), {}, "anchor");
            for (const std::string& k: anchorKeys()) {
                if (!callerAnchor[k].isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "anchor." + k + " must be a string");
            }
            uint64_t height = decimalString(callerAnchor["height"], "anchor.height", 0xFFFFFFFFull);
            std::string hash = hex64(callerAnchor["hash"], "anchor.hash");
            uint64_t generation = decimalString(callerAnchor["generation"], "anchor.generation", UINT64_MAX);
            requireUsableIdentity(s);
            if (!a.committed) throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "the index has not committed any block yet");
            if (c.tipHeight > a.height) {
                throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "index committed " + u64s(a.height) + ", DigiByte Core tip is " + u64s(c.tipHeight));
            }
            if ((c.tipHeight < a.height) || (coreHashAt(a.height) != a.hash)) {
                throw ApiError(ERR_REJECTED, "INDEX_REORG", "the committed anchor " + a.hash + " is not on DigiByte Core's active chain");
            }
            IndexIdentity id = readIdentity(s);
            AnchorFields now = anchorFields(a, id, c.genesis);
            if (callerAnchor["networkGenesis"].asString() != now.networkGenesis) {
                throw ApiError(ERR_REJECTED, "CHAIN_MISMATCH", "anchor.networkGenesis is not this network");
            }
            if ((callerAnchor["dbInstanceId"].asString() != now.dbInstanceId) || (callerAnchor["schemaVersion"].asString() != now.schemaVersion) ||
                (callerAnchor["decoderSemantics"].asString() != now.decoderSemantics) ||
                (callerAnchor["decoderCommit"].asString() != now.decoderCommit) ||
                (callerAnchor["indexedDecoderCommits"].asString() != now.indexedDecoderCommits)) {
                throw ApiError(ERR_REJECTED, "ANCHOR_STALE", "the anchor names another index instance, schema or decoder; the index was rebuilt "
                                                             "or the decoder changed since it was issued");
            }
            if ((height != a.height) || (hash != a.hash)) {
                throw ApiError(ERR_REJECTED, (height == a.height) ? "INDEX_REORG" : "ANCHOR_STALE",
                               "caller anchor " + u64s(height) + "/" + hash + " is not the committed anchor " + u64s(a.height) + "/" + a.hash);
            }
            if (generation != a.generation) {
                throw ApiError(ERR_REJECTED, "ANCHOR_STALE", "the index rewound and replayed since the anchor was issued (generation " +
                                                             u64s(generation) + ", now " + u64s(a.generation) + ")");
            }
            AnchorFields given;
            given.networkGenesis = callerAnchor["networkGenesis"].asString();
            given.height = callerAnchor["height"].asString();
            given.hash = hash;
            given.generation = callerAnchor["generation"].asString();
            given.dbInstanceId = callerAnchor["dbInstanceId"].asString();
            given.schemaVersion = callerAnchor["schemaVersion"].asString();
            given.decoderSemantics = callerAnchor["decoderSemantics"].asString();
            given.decoderCommit = callerAnchor["decoderCommit"].asString();
            given.indexedDecoderCommits = callerAnchor["indexedDecoderCommits"].asString();
            if ((callerAnchor["anchorId"].asString() != anchorId(given)) || (anchorId(given) != anchorId(now))) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "anchor.anchorId does not commit to the anchor fields");
            }
        }

        //after the work: the anchor, the index identity and Core's tip must not have moved, or
        //nothing read is trusted (REV-06: every anchored method, getevidence included)
        void requireUnchanged(Snapshot& before, const Snapshot::Anchor& a, const ChainState& c) {
            testPause();
            Snapshot after(dbFile());
            Snapshot::Anchor a2 = after.anchor();
            IndexIdentity i1 = readIdentity(before);
            IndexIdentity i2 = readIdentity(after);
            ChainState c2 = chainState();
            if ((i1.instance != i2.instance) || (i1.schema != i2.schema) || (i1.semantics != i2.semantics) || (i1.indexedCommits != i2.indexedCommits)) {
                throw ApiError(ERR_REJECTED, "ANCHOR_STALE", "the index identity changed while the request was being answered");
            }
            if ((a2.generation != a.generation) || (a2.committed != a.committed) || (a2.height != a.height) || (a2.hash != a.hash)) {
                throw ApiError(ERR_REJECTED, (a2.generation != a.generation) ? "INDEX_REORG" : "ANCHOR_STALE",
                               "the committed anchor moved while the request was being answered; retry with the new anchor");
            }
            if (c2.tipHash != c.tipHash) {
                throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "DigiByte Core's tip moved while the request was being answered; retry");
            }
            uint64_t p1 = 0;
            uint64_t p2 = 0;
            bool pr1 = before.prunedBelow(p1);
            bool pr2 = after.prunedBelow(p2);
            if ((pr1 != pr2) || (p1 != p2)) throw ApiError(ERR_REJECTED, "HISTORY_INCOMPLETE", "the index pruned history while the request was being answered");
        }

        /*
         * ---------- lineage (REV-07) ----------
         */
        bool assetFromRow(Snapshot& s, const Snapshot::UtxoRow& row, DigiAsset& out, std::string& why) {
            Snapshot::AssetRow ar;
            if (!s.asset(row.assetIndex, ar)) {
                why = "indexed asset " + u64s(row.assetIndex) + " has no asset record";
                return false;
            }
            DigiAssetRules rules;
            if (!ar.rules.empty()) {
                size_t i = 0;
                deserialize(ar.rules, i, rules);
            }
            out = DigiAsset(ar.assetIndex, ar.assetId, ar.cid, KYC(ar.issueAddress), rules,
                            static_cast<unsigned int>(ar.heightCreated), static_cast<unsigned int>(ar.heightUpdated), row.amount);
            return true;
        }

        struct VerifiedHeader {
            uint64_t height = 0;
            uint64_t time = 0;
            std::string hash;
        };

        //a block header that is on Core's active chain, at or below the anchor, the same block the
        //index holds, and inside complete history
        std::string verifiedBlock(Snapshot& s, const Snapshot::Anchor& a, const Coverage& cov, const std::string& blockHash,
                                  VerifiedHeader& out, std::string& code) {
            Json::Value p = args();
            p.append(blockHash);
            Json::Value header;
            try {
                header = coreCall("getblockheader", p);
            } catch (const DigiByteException&) {
                code = "INDEX_REORG";
                return "DigiByte Core does not know block " + blockHash;
            }
            out.hash = header["hash"].asString();
            out.height = header["height"].asUInt64();
            out.time = header["time"].asUInt64();
            if ((out.hash != blockHash) || !header["time"].isIntegral() || (out.time == 0)) {
                code = "CONTEXT_UNAVAILABLE";
                return "DigiByte Core's header for " + blockHash + " is unusable";
            }
            if (header["confirmations"].asInt() < 1) {
                code = "INDEX_REORG";
                return "block " + blockHash + " is not on the active chain";
            }
            std::string gap = historyGap(cov, a, out.height);
            if (!gap.empty()) {
                code = (!a.committed || (out.height > a.height)) ? "INDEX_BEHIND" : "HISTORY_INCOMPLETE";
                return gap;
            }
            std::string indexed;
            if (!s.blockHash(out.height, indexed) || (indexed != blockHash)) {
                code = "INDEX_REORG";
                return "the index holds a different block at height " + u64s(out.height);
            }
            return "";
        }

        /*
         * ---------- lineage (REV-07, REV-13, REV-14) ----------
         *
         * An asset-carrying output is DA_ELIGIBLE only when the transaction that created it, and
         * every ancestor that carried the same assets back to their issuances, is re-decoded by the
         * existing decoder at its own verified block and agrees exactly with the index.
         *
         * REV-13: an issuance ends the walk only after it is itself re-decoded: it must spend no
         * assets, the decoder must classify it as a clean issuance, and the decoded asset identity
         * (assetId, CID, issuer, rules) and per-output quantities must equal the indexed records.
         * Every input's parent must lie in verified, complete history, so a missing asset row
         * really means "no assets" (no hidden bystanders).
         *
         * REV-14: per request at most MAX_LINEAGE_TXS transactions are newly re-decoded and at most
         * MAX_LINEAGE_NODES are visited.  Results are kept as checkpoints in a separate SQLite file
         * beside chain.db (never chain.db itself): LOCAL = this transaction re-decoded and matched
         * the index.  There is no whole-lineage shortcut: every request still walks the complete
         * asset ancestry and re-validates every checkpoint (so rows changed in place anywhere in
         * the ancestry are detected); a valid checkpoint only saves the re-decode.  A checkpoint is keyed by the
         * database instance, schema, decoder semantics and decoder commit, and bound to the
         * transaction's block hash and an evidence hash over its indexed rows; it is reused only
         * if that block is still on the active chain, still the indexed block, still inside
         * complete history, and the evidence hash still matches.  Otherwise it is discarded and
         * the work redone.  When the budget runs out the request fails with LINEAGE_INCOMPLETE;
         * the checkpoints already written let a retry continue where it stopped.
         */
        constexpr size_t MAX_LINEAGE_NODES = 4096;
        const char* const LINEAGE_INCOMPLETE_PREFIX = "incomplete: ";

        class CheckpointStore {
            sqlite3* _db = nullptr;
            std::string _key[4];

        public:
            bool enabled = false;
            std::string why;
            size_t hits = 0, writes = 0, discarded = 0;

            CheckpointStore(const std::string& file, const IndexIdentity& id, bool want) {
                if (!want) {
                    why = "disabled by configuration (dsassetlineagecheckpoints=0)";
                    return;
                }
                _key[0] = id.instance;
                _key[1] = id.schema;
                _key[2] = id.semantics;
                _key[3] = decoderCommit();
                if (sqlite3_open_v2(file.c_str(), &_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
                    why = std::string("checkpoint file could not be opened: ") + (_db ? sqlite3_errmsg(_db) : "?");
                    return;
                }
                sqlite3_busy_timeout(_db, 3000);
                const char* sql = "CREATE TABLE IF NOT EXISTS lineage(instance TEXT NOT NULL, schema TEXT NOT NULL, semantics TEXT NOT NULL, "
                                  "decoder TEXT NOT NULL, txid TEXT NOT NULL, kind TEXT NOT NULL, blockhash TEXT NOT NULL, height INTEGER NOT NULL, "
                                  "evidence TEXT NOT NULL, parents TEXT NOT NULL, PRIMARY KEY(instance, schema, semantics, decoder, txid, kind))";
                if (sqlite3_exec(_db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
                    why = std::string("checkpoint table could not be created: ") + sqlite3_errmsg(_db);
                    return;
                }
                enabled = true;
            }
            ~CheckpointStore() {
                if (_db) sqlite3_close(_db);
            }
            CheckpointStore(const CheckpointStore&) = delete;
            CheckpointStore& operator=(const CheckpointStore&) = delete;

            struct Entry {
                std::string blockHash;
                uint64_t height = 0;
                std::string evidence;
                std::vector<std::string> parents;
            };

            bool get(const std::string& txid, const std::string& kind, Entry& e) {
                if (!enabled) return false;
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(_db, "SELECT blockhash, height, evidence, parents FROM lineage WHERE instance=? AND schema=? AND semantics=? "
                                            "AND decoder=? AND txid=? AND kind=?", -1, &st, nullptr) != SQLITE_OK) return false;
                for (int i = 0; i < 4; i++) sqlite3_bind_text(st, i + 1, _key[i].c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 5, txid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 6, kind.c_str(), -1, SQLITE_TRANSIENT);
                bool found = false;
                if (sqlite3_step(st) == SQLITE_ROW) {
                    found = true;
                    e.blockHash = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                    int64_t h = sqlite3_column_int64(st, 1);
                    e.height = (h < 0) ? 0 : static_cast<uint64_t>(h);
                    e.evidence = reinterpret_cast<const char*>(sqlite3_column_text(st, 2));
                    std::string p = reinterpret_cast<const char*>(sqlite3_column_text(st, 3));
                    e.parents.clear();
                    for (size_t i = 0; i + 64 <= p.size(); i += 65) e.parents.push_back(p.substr(i, 64));
                }
                sqlite3_finalize(st);
                return found;
            }

            void put(const std::string& txid, const std::string& kind, const Entry& e) {
                if (!enabled) return;
                std::string parents;
                for (const std::string& p: e.parents) parents += (parents.empty() ? "" : ",") + p;
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(_db, "INSERT OR REPLACE INTO lineage VALUES(?,?,?,?,?,?,?,?,?,?)", -1, &st, nullptr) != SQLITE_OK) return;
                for (int i = 0; i < 4; i++) sqlite3_bind_text(st, i + 1, _key[i].c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 5, txid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 6, kind.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 7, e.blockHash.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 8, static_cast<int64_t>(e.height));
                sqlite3_bind_text(st, 9, e.evidence.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 10, parents.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_DONE) writes++;
                sqlite3_finalize(st);
            }

            void erase(const std::string& txid) {
                if (!enabled) return;
                sqlite3_stmt* st = nullptr;
                if (sqlite3_prepare_v2(_db, "DELETE FROM lineage WHERE instance=? AND schema=? AND semantics=? AND decoder=? AND txid=?", -1, &st,
                                       nullptr) != SQLITE_OK) return;
                for (int i = 0; i < 4; i++) sqlite3_bind_text(st, i + 1, _key[i].c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 5, txid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(st);
                sqlite3_finalize(st);
                discarded++;
            }
        };

        //set once when the listener starts (main.cpp); default on
        std::atomic<bool> g_lineageCheckpoints{true};

        struct Lineage {
            Snapshot& s;
            const Snapshot::Anchor& a;
            Coverage cov;
            std::map<std::string, std::string> memo; //txid -> "" verified, else why not
            size_t visited = 0;                      //nodes touched this request (cache hits included)
            size_t fresh = 0;                        //transactions newly re-decoded this request
            CheckpointStore store;
            Lineage(Snapshot& snap, const Snapshot::Anchor& anchor)
                : s(snap), a(anchor), cov(coverage(snap, anchor)), store(dbFile() + ".dslineage", readIdentity(snap), g_lineageCheckpoints.load()) {}
        };

        getrawtransaction_t candidateData(const RawTx& tx, const Json::Value& decoded, const ExactJson& exact, std::vector<Diag>& diags);

        //the index's own facts about txid: every row it created and every row it spent
        std::string evidenceHash(Snapshot& s, const std::string& txid, const std::string& blockHash) {
            std::string canonical = "dsasset-lineage-evidence/1|" + txid + "|" + blockHash;
            auto row = [](const Snapshot::UtxoRow& r) {
                return "|" + r.txid + ":" + std::to_string(r.vout) + ":" + r.address + ":" + (r.hasAout ? std::to_string(r.aout) : "-") + ":" +
                       std::to_string(r.assetIndex) + ":" + std::to_string(r.amount) + ":" + std::to_string(r.heightCreated) + ":" +
                       (r.issuance ? "i" : "t");
            };
            std::vector<std::string> created, spent;
            for (const Snapshot::UtxoRow& r: s.rowsCreatedBy(txid)) created.push_back(row(r));
            for (const Snapshot::UtxoRow& r: s.rowsSpentBy(txid)) spent.push_back(row(r));
            std::sort(created.begin(), created.end());
            std::sort(spent.begin(), spent.end());
            canonical += "|created";
            for (const std::string& c: created) canonical += c;
            canonical += "|spent";
            for (const std::string& c: spent) canonical += c;
            SHA256 sha;
            sha.update(canonical);
            return SHA256::toString(sha.digest());
        }

        //a checkpoint is usable only while its block is still verified and its evidence unchanged
        bool checkpointValid(Lineage& L, const std::string& txid, const CheckpointStore::Entry& e) {
            VerifiedHeader hdr;
            std::string code;
            if (!verifiedBlock(L.s, L.a, L.cov, e.blockHash, hdr, code).empty()) return false;
            if (hdr.height != e.height) return false;
            return evidenceHash(L.s, txid, e.blockHash) == e.evidence;
        }

        //this transaction alone: bytes, block, inputs and the existing decoder agree with the index.
        //On success fills the parents that carried assets into it and the checkpoint evidence.
        std::string verifyLocal(Lineage& L, const std::string& txid, CheckpointStore::Entry& out) {
            Snapshot& s = L.s;
            std::vector<Snapshot::UtxoRow> created = s.rowsCreatedBy(txid);
            bool anyIssuance = false;
            bool anyTransfer = false;
            for (const Snapshot::UtxoRow& r: created) {
                if (!r.hasAout) continue;
                (r.issuance ? anyIssuance : anyTransfer) = true;
            }
            if (anyIssuance && anyTransfer) return txid + " both issues and moves assets; outside the profile";
            if (!anyIssuance && !anyTransfer) return txid + " created no indexed asset rows";

            //the creating transaction's bytes and verified block context
            Json::Value raw;
            try {
                Json::Value p = args();
                p.append(txid);
                p.append(true);
                raw = coreCall("getrawtransaction", p);
            } catch (const DigiByteException& e) {
                return "DigiByte Core does not know " + txid + " (" + e.getMessage() + ")";
            }
            if (!raw.isMember("blockhash")) return txid + " is not confirmed";
            RawTx tx;
            try {
                tx = parseRawTransaction(raw["hex"].asString(), 4000000);
            } catch (const RawTxError& e) {
                return txid + " bytes do not parse: " + e.what();
            }
            if (tx.txid != txid) return txid + " bytes hash to " + tx.txid;
            VerifiedHeader hdr;
            std::string code;
            std::string bad = verifiedBlock(s, L.a, L.cov, raw["blockhash"].asString(), hdr, code);
            if (!bad.empty()) return code + ": " + bad;
            if (tx.vin.size() > MAX_OUTPOINTS) return txid + " has more inputs than the lineage check reads";

            //inputs: each parent's bytes, its verified block (REV-13 completeness) and indexed asset rows
            std::map<std::pair<std::string, uint32_t>, std::vector<Snapshot::UtxoRow>> spent;
            for (const Snapshot::UtxoRow& r: s.rowsSpentBy(txid)) spent[{r.txid, r.vout}].push_back(r);
            std::vector<AssetUTXO> inputs;
            std::map<std::string, uint64_t> inAssets;
            std::set<std::string> parentsWithAssets;
            for (const RawTxIn& in: tx.vin) {
                AssetUTXO u;
                u.txid = in.prevTxid;
                u.vout = static_cast<uint16_t>(in.prevVout);
                u.digibyte = 0;
                Json::Value praw;
                try {
                    Json::Value p = args();
                    p.append(in.prevTxid);
                    p.append(true);
                    praw = coreCall("getrawtransaction", p);
                } catch (const DigiByteException& e) {
                    return "parent " + in.prevTxid + " unknown to DigiByte Core";
                }
                RawTx ptx;
                try {
                    ptx = parseRawTransaction(praw["hex"].asString(), 4000000);
                } catch (const RawTxError& e) {
                    return "parent " + in.prevTxid + " bytes do not parse";
                }
                if ((ptx.txid != in.prevTxid) || (in.prevVout >= ptx.vout.size())) return "parent " + in.prevTxid + " does not match the input";
                if (!praw.isMember("blockhash")) return "parent " + in.prevTxid + " is not confirmed";
                VerifiedHeader phdr;
                std::string pcode;
                std::string pbad = verifiedBlock(s, L.a, L.cov, praw["blockhash"].asString(), phdr, pcode);
                if (!pbad.empty()) return "parent " + in.prevTxid + " of " + txid + " is outside verified history (" + pcode + ": " + pbad + ")";
                u.digibyte = ptx.vout[in.prevVout].atoms;
                std::vector<std::string> addrs;
                std::string why;
                if (!strictAddresses(praw["vout"][in.prevVout]["scriptPubKey"], addrs, why)) return why;
                if (addrs.size() == 1) u.address = addrs[0];
                auto rows = spent.find({in.prevTxid, in.prevVout});
                if (rows != spent.end()) {
                    for (const Snapshot::UtxoRow& r: rows->second) {
                        if (!r.hasAout) continue;
                        DigiAsset asset;
                        if (!assetFromRow(s, r, asset, why)) return why;
                        if (!checked::add(inAssets[asset.getAssetId()], asset.getCount(), inAssets[asset.getAssetId()])) {
                            return "input asset quantities of " + txid + " overflow";
                        }
                        u.assets.push_back(asset);
                        parentsWithAssets.insert(in.prevTxid);
                    }
                }
                inputs.push_back(u);
            }
            if (anyIssuance && !inAssets.empty()) return "issuance " + txid + " also spends existing assets (bystander assets); outside the profile";
            if (anyTransfer && inAssets.empty()) return txid + " created asset rows without asset inputs";

            //decode the creating transaction again with the existing decoder at its own height and time
            CoreExact decoded;
            try {
                Json::Value p = args();
                p.append(raw["hex"].asString());
                decoded = coreCallExact("decoderawtransaction", p);
            } catch (const DigiByteException& e) {
                return "DigiByte Core cannot decode " + txid;
            }
            std::vector<Diag> diags;
            getrawtransaction_t data = candidateData(tx, decoded.json, decoded.exact, diags);
            if (!diags.empty()) return txid + ": " + diags[0].message;
            int nulldata = 0;
            for (const vout_t& o: data.vout) nulldata += (o.scriptPubKey.type == "nulldata") ? 1 : 0;
            if (nulldata != 1) return txid + " does not carry exactly one OP_RETURN";
            unsigned char version = 0;
            unsigned char opcode = 0;
            BitIO payload;
            DigiAsset::decodeAssetTxHeader(data, version, opcode, payload);
            if (anyIssuance) {
                if ((version != 3) || (opcode == 0) || (opcode >= 16)) return "issuance " + txid + " is not a v3 issuance (opcode " + std::to_string(opcode) + ")";
            } else if ((version != 3) || (opcode != 0x15)) {
                return txid + " is not a v3 transfer (opcode " + std::to_string(opcode) + ")";
            }
            std::map<unsigned int, std::map<std::string, uint64_t>> decodedOut;
            std::map<std::string, DigiAsset> issued; //assetId -> decoded issuance asset
            try {
                DigiByteTransaction d = DigiByteTransaction::decodeCandidate(data, static_cast<unsigned int>(hdr.height), hdr.time, inputs,
                                                                             [&s](const std::string& a) { return s.isWatchAddress(a); });
                const DigiByteTransaction::DecodeDiagnostics& dd = d.getDecodeDiagnostics();
                if (dd.transferFallback) return txid + " used the transfer fallback";
                if (dd.implicitLeftover) return txid + " relied on the implicit leftover rule";
                if (dd.ruleFailure || dd.ruleCheckSkipped) return txid + " evaluated asset rules";
                if (dd.assetDecodeException) return txid + " raised a decoder exception (" + dd.assetDecodeReason + ")";
                if (d.isUnintentionalBurn() || d.isBurn(true)) return txid + " burns assets";
                if (anyIssuance) {
                    if (!d.isIssuance()) return "the decoder does not classify " + txid + " as an issuance";
                } else if (d.isIssuance() || !d.isTransfer(false)) {
                    return txid + " is not a plain transfer";
                }
                std::map<std::string, uint64_t> outTotal;
                for (unsigned int i = 0; i < d.getOutputCount(); i++) {
                    for (const DigiAsset& asset: d.getOutput(i).assets) {
                        if (!checked::add(decodedOut[i][asset.getAssetId()], asset.getCount(), decodedOut[i][asset.getAssetId()]) ||
                            !checked::add(outTotal[asset.getAssetId()], asset.getCount(), outTotal[asset.getAssetId()])) {
                            return "output asset quantities of " + txid + " overflow";
                        }
                        if (anyIssuance) issued.emplace(asset.getAssetId(), asset);
                    }
                }
                if (anyTransfer && (outTotal != inAssets)) return txid + " does not conserve asset quantities";
                if (anyIssuance && (issued.size() != 1)) return "issuance " + txid + " decodes to " + std::to_string(issued.size()) + " asset identities";
            } catch (const std::exception& e) {
                return "the decoder refused " + txid + ": " + e.what();
            }

            //the re-decode must agree exactly with what the index recorded
            std::map<unsigned int, std::map<std::string, uint64_t>> indexedOut;
            for (const Snapshot::UtxoRow& r: created) {
                if (!r.hasAout) continue;
                Snapshot::AssetRow ar;
                if (!s.asset(r.assetIndex, ar)) return "indexed asset " + u64s(r.assetIndex) + " has no asset record";
                if (!checked::add(indexedOut[r.vout][ar.assetId], r.amount, indexedOut[r.vout][ar.assetId])) return "indexed quantities overflow";
                if (anyIssuance) {
                    //REV-13: the indexed asset record must be exactly the decoded issuance
                    auto it = issued.find(ar.assetId);
                    if (it == issued.end()) return "issuance " + txid + " did not issue indexed asset " + ar.assetId;
                    const DigiAsset& da = it->second;
                    if (da.getCID() != ar.cid) return "issuance " + txid + ": indexed CID differs from the decoded issuance";
                    if (da.getIssuer().getAddress() != ar.issueAddress) return "issuance " + txid + ": indexed issuer differs from the decoded issuance";
                    if (!ar.rules.empty() || ar.hasExpires || !da.getRules().empty()) return "issuance " + txid + " carries rules; outside the profile";
                    std::vector<std::string> its = s.issuanceTxids(r.assetIndex);
                    if ((its.size() != 1) || (its[0] != txid)) return "asset " + ar.assetId + " is not indexed as issued by " + txid + " alone";
                }
            }
            for (auto it = decodedOut.begin(); it != decodedOut.end();) it = it->second.empty() ? decodedOut.erase(it) : std::next(it);
            if (decodedOut != indexedOut) return "the index disagrees with the re-decoded allocation of " + txid;

            out.blockHash = hdr.hash;
            out.height = hdr.height;
            out.evidence = evidenceHash(s, txid, hdr.hash);
            out.parents.assign(parentsWithAssets.begin(), parentsWithAssets.end());
            return "";
        }

        //"" when txid (the creator of some asset-carrying output) is in the profile lineage.
        //Iterative depth-first walk (no recursion), bounded, checkpointed.
        std::string verifyCreator(Lineage& L, const std::string& root) {
            auto known = L.memo.find(root);
            if (known != L.memo.end()) return known->second;
            struct Frame {
                std::string txid;
                std::vector<std::string> parents;
                size_t next = 0;
                bool loaded = false;
                CheckpointStore::Entry entry;
            };
            std::vector<Frame> stack;
            std::set<std::string> open;
            stack.push_back(Frame{root});
            open.insert(root);
            auto failAll = [&](const std::string& why) {
                for (const Frame& f: stack) L.memo[f.txid] = why;
                return why;
            };
            while (!stack.empty()) {
                Frame& f = stack.back();
                if (!f.loaded) {
                    if (++L.visited > MAX_LINEAGE_NODES) {
                        return failAll(std::string(LINEAGE_INCOMPLETE_PREFIX) + "the lineage visits more than " + u64s(MAX_LINEAGE_NODES) +
                                       " transactions in one request");
                    }
                    //No whole-lineage shortcut: every request walks the complete asset ancestry and
                    //re-validates EACH transaction's checkpoint (block on the active chain at the same
                    //height, index rows hashing to the same evidence).  A checkpoint only saves the
                    //re-decode; an ancestor's rows changed in place are still detected.
                    CheckpointStore::Entry e;
                    bool haveLocal = L.store.get(f.txid, "LOCAL", e);
                    if (haveLocal && checkpointValid(L, f.txid, e)) {
                        L.store.hits++;
                    } else {
                        if (haveLocal) L.store.erase(f.txid);
                        if (L.fresh >= MAX_LINEAGE_TXS) {
                            //resumable only when progress is actually persisted; otherwise a retry
                            //would repeat the same work and fail again: refuse, not "incomplete"
                            if (!L.store.enabled) {
                                return failAll("more than " + u64s(MAX_LINEAGE_TXS) + " transactions need re-decoding and checkpoints are " +
                                               L.store.why + "; the lineage cannot be verified within the per-request bound");
                            }
                            return failAll(std::string(LINEAGE_INCOMPLETE_PREFIX) + "more than " + u64s(MAX_LINEAGE_TXS) +
                                           " transactions need re-decoding; verified progress was checkpointed, retry to continue");
                        }
                        L.fresh++;
                        std::string why = verifyLocal(L, f.txid, e);
                        if (!why.empty()) return failAll(why);
                        L.store.put(f.txid, "LOCAL", e);
                    }
                    f.entry = e;
                    f.parents = e.parents;
                    f.loaded = true;
                }
                if (f.next < f.parents.size()) {
                    std::string p = f.parents[f.next++];
                    auto m = L.memo.find(p);
                    if (m != L.memo.end()) {
                        if (!m->second.empty()) return failAll(m->second);
                        continue;
                    }
                    if (open.count(p)) return failAll("lineage cycle at " + p);
                    open.insert(p);
                    stack.push_back(Frame{p});
                    continue;
                }
                L.memo[f.txid] = "";
                open.erase(f.txid);
                stack.pop_back();
            }
            return "";
        }
        /*
         * ---------- prevout resolution ----------
         */
        struct Resolved {
            Json::Value json{Json::objectValue};
            std::vector<Diag> diags;
            AssetUTXO utxo;
            uint64_t atoms = 0;
            std::string script;
            bool carriesAssets = false;
        };

        bool validateAddressScript(const std::string& address, const std::string& scriptHex) {
            Json::Value p = args();
            p.append(address);
            Json::Value v = coreCall("validateaddress", p);
            return v["isvalid"].asBool() && (v["scriptPubKey"].asString() == scriptHex);
        }

        Resolved resolveOutpoint(Lineage& L, const Outpoint& op, int index) {
            Snapshot& s = L.s;
            const Snapshot::Anchor& a = L.a;
            Resolved r;
            auto fail = [&r, index](const std::string& code, const std::string& msg) { r.diags.push_back({code, msg, index}); };
            r.json["txid"] = op.txid;
            r.json["vout"] = op.vout;
            r.utxo.txid = op.txid;
            r.utxo.vout = static_cast<uint16_t>(op.vout);
            r.utxo.digibyte = 0;
            auto finish = [&r]() {
                r.json["complete"] = r.diags.empty();
                if (!r.diags.empty()) r.json["classification"] = "REJECTED";
                r.json["diagnostics"] = diagsJson(r.diags);
                return r;
            };

            //native transaction, from the actual bytes
            Json::Value raw;
            try {
                Json::Value p = args();
                p.append(op.txid);
                p.append(true);
                raw = coreCall("getrawtransaction", p);
            } catch (const DigiByteException& e) {
                fail("PREVOUT_UNKNOWN", "DigiByte Core does not know " + op.txid + " (" + e.getMessage() + ")");
                return finish();
            }
            RawTx tx;
            try {
                tx = parseRawTransaction(raw["hex"].asString(), 4000000);
            } catch (const RawTxError& e) {
                fail("PREVOUT_UNKNOWN", std::string("parent transaction bytes do not parse: ") + e.what());
                return finish();
            }
            if (tx.txid != op.txid) {
                fail("PREVOUT_UNKNOWN", "parent bytes hash to " + tx.txid);
                return finish();
            }
            if (op.vout >= tx.vout.size()) {
                fail("PREVOUT_UNKNOWN", "parent has only " + std::to_string(tx.vout.size()) + " outputs");
                return finish();
            }
            const RawTxOut& out = tx.vout[op.vout];
            r.atoms = out.atoms;
            r.script = out.scriptPubKeyHex;
            r.utxo.digibyte = out.atoms;
            r.json["scriptPubKey"] = out.scriptPubKeyHex;
            r.json["dgbAtoms"] = u64s(out.atoms);

            //DigiDollar / collateral exclusion: Core's own marker, plus anything the index holds
            r.json["ddCents"] = "0";
            r.json["ddCollateral"] = false;
            if (isDigiDollarVersion(tx.version) || raw.isMember("digidollar")) {
                fail("UNSUPPORTED_DD_MIX", "the creating transaction carries DigiByte Core's DigiDollar version marker");
            }
            if (s.digiDollarOutpoint(op.txid, op.vout)) {
                r.json["ddCollateral"] = true;
                fail("UNSUPPORTED_DD_MIX", "the index records this output as a DigiDollar output or vault");
            }

            //script: recognized type, exactly one unambiguous address, which must encode this script
            const Json::Value& spk = raw["vout"][op.vout]["scriptPubKey"];
            std::string type = spk["type"].asString();
            std::vector<std::string> addresses;
            std::string why;
            r.json["scriptType"] = type;
            if (spk["hex"].asString() != out.scriptPubKeyHex) fail("UNSUPPORTED_SCRIPT", "Core's decoded script differs from the bytes");
            if (!strictAddresses(spk, addresses, why)) {
                fail("UNSUPPORTED_SCRIPT", why);
            } else if (!recognizedScriptType(type) || (addresses.size() != 1)) {
                fail("UNSUPPORTED_SCRIPT", "script type " + type + " is outside the supported profile");
            } else if (!validateAddressScript(addresses[0], out.scriptPubKeyHex)) {
                fail("UNSUPPORTED_SCRIPT", "address " + addresses[0] + " does not encode the output script");
            } else {
                r.utxo.address = addresses[0];
                r.json["address"] = addresses[0];
            }

            //confirmed, on the active chain, at or below the committed anchor, same block in the
            //index, inside complete history
            if (!raw.isMember("blockhash")) {
                fail("PREVOUT_UNCONFIRMED", "the creating transaction is not confirmed");
                return finish();
            }
            std::string blockHash = raw["blockhash"].asString();
            VerifiedHeader hdr;
            std::string code;
            std::string bad = verifiedBlock(s, a, L.cov, blockHash, hdr, code);
            r.json["sourceBlock"]["height"] = u64s(hdr.height);
            r.json["sourceBlock"]["hash"] = blockHash;
            if (!bad.empty()) fail(code, bad);

            //unspent, counting the mempool; the value compared exactly (REV-09)
            Json::Value tp = args();
            tp.append(op.txid);
            tp.append(op.vout);
            tp.append(true);
            CoreExact txout = coreCallExact("gettxout", tp);
            if (txout.json.isNull()) {
                fail("PREVOUT_SPENT", "spent on the active chain or by a mempool transaction");
            } else {
                if (txout.json["scriptPubKey"]["hex"].asString() != out.scriptPubKeyHex) fail("UNSUPPORTED_SCRIPT", "gettxout script differs from the bytes");
                if (!exactAmountEquals(txout.exact.get("value"), out.atoms)) fail("AMOUNT_MISMATCH", "gettxout value differs from the bytes");
            }

            //DigiAsset facts from the committed snapshot
            std::vector<Snapshot::UtxoRow> rows = s.outpointRows(op.txid, op.vout);
            Json::Value assets(Json::arrayValue);
            std::map<std::string, uint64_t> seenAmounts;
            for (const Snapshot::UtxoRow& row: rows) {
                if (row.destroyed) {
                    //P03-D01: only a contradiction when Core reports the output UNSPENT; when Core also
                    //reports it spent the index agrees and PREVOUT_SPENT (above) is the whole answer
                    if (!txout.json.isNull()) {
                        fail("INDEX_REORG", "the index marks this output spent at height " + u64s(row.heightDestroyed) + " but Core reports it unspent");
                    }
                    continue;
                }
                if (!r.utxo.address.empty() && (row.address != r.utxo.address)) fail("UNSUPPORTED_SCRIPT", "indexed address differs from the output's address");
                if (!row.hasAout) {
                    if (row.amount != out.atoms) fail("AMOUNT_MISMATCH", "indexed DGB amount differs from the bytes");
                    continue;
                }
                r.carriesAssets = true;
                Snapshot::AssetRow ar;
                if (!s.asset(row.assetIndex, ar)) {
                    fail("ASSET_UNKNOWN", "indexed asset " + u64s(row.assetIndex) + " has no asset record");
                    continue;
                }
                Json::Value aj(Json::objectValue);
                aj["assetId"] = ar.assetId;
                aj["atoms"] = u64s(row.amount);
                aj["localAssetIndex"] = u64s(ar.assetIndex);
                if (s.assetIndexesForId(ar.assetId).size() != 1) fail("AMBIGUOUS_ID", ar.assetId + " maps to more than one asset index");
                DigiAsset asset;
                if (!assetFromRow(s, row, asset, why)) {
                    fail("ASSET_UNKNOWN", why);
                    continue;
                }
                if (!checked::add(seenAmounts[ar.assetId], row.amount, seenAmounts[ar.assetId])) fail("AMOUNT_OUT_OF_RANGE", "indexed quantities overflow");
                aj["divisibility"] = asset.getDecimals();
                aj["locked"] = asset.isLocked();
                aj["aggregation"] = asset.isAggregable() ? "aggregable" : (asset.isHybrid() ? "hybrid" : "dispersed");
                aj["rules"] = (ar.rules.empty() && !ar.hasExpires) ? "none" : "present";
                if (!ar.rules.empty() || ar.hasExpires) fail("UNSUPPORTED_RULE", ar.assetId + " has rules; only rule-free assets are supported");
                if (!asset.isLocked() || !asset.isAggregable()) fail("UNSUPPORTED_RULE", ar.assetId + " is not a locked aggregable asset");
                std::vector<std::string> issuances = s.issuanceTxids(ar.assetIndex);
                if (issuances.size() != 1) {
                    fail(issuances.empty() ? "ASSET_UNKNOWN" : "AMBIGUOUS_ID", ar.assetId + " has " + std::to_string(issuances.size()) + " indexed issuance transactions");
                } else {
                    aj["issuanceTxid"] = issuances[0];
                    try {
                        getrawtransaction_t itx = core()->getrawtransaction(issuances[0], true);
                        unsigned char version = 0;
                        unsigned char opcode = 0;
                        BitIO data;
                        DigiAsset::decodeAssetTxHeader(itx, version, opcode, data);
                        aj["issuanceVersion"] = version;
                        if ((version != 3) || (opcode == 0) || (opcode >= 16)) fail("UNSUPPORTED_RULE", ar.assetId + " was not issued by a v3 issuance");
                    } catch (const std::exception& e) {
                        fail("ASSET_UNKNOWN", ar.assetId + " issuance could not be read: " + e.what());
                    }
                }
                r.utxo.assets.push_back(asset);
                assets.append(aj);
            }
            //REV-10: an asset may only be spent from a script type whose asset spend path is enabled
            if (r.carriesAssets && !assetInputType(type)) fail("UNSUPPORTED_SCRIPT", "spending assets from script type " + type + " is outside the enabled profile");
            //REV-07/13/14: eligibility requires the creating transaction to be in the verified lineage
            if (r.carriesAssets) {
                size_t visitedBefore = L.visited;
                size_t freshBefore = L.fresh;
                size_t hitsBefore = L.store.hits;
                std::string lineage = verifyCreator(L, op.txid);
                Json::Value lj(Json::objectValue);
                bool incomplete = lineage.rfind(LINEAGE_INCOMPLETE_PREFIX, 0) == 0;
                lj["status"] = lineage.empty() ? "VERIFIED" : (incomplete ? "INCOMPLETE" : "UNVERIFIED");
                lj["transactionsVisited"] = u64s(L.visited - visitedBefore);
                lj["transactionsReplayed"] = u64s(L.fresh - freshBefore);
                lj["checkpointsUsed"] = u64s(L.store.hits - hitsBefore);
                lj["checkpoints"] = L.store.enabled ? Json::Value("enabled") : Json::Value(L.store.why);
                if (!lineage.empty()) {
                    lj["reason"] = lineage;
                    if (incomplete) {
                        fail("LINEAGE_INCOMPLETE", lineage.substr(std::string(LINEAGE_INCOMPLETE_PREFIX).size()));
                    } else {
                        fail("LINEAGE_UNVERIFIED", lineage);
                    }
                }
                for (Json::Value& aj: assets) aj["lineage"] = lj;
            }
            r.json["assets"] = assets;
            if (r.carriesAssets) {
                r.json["classification"] = "DA_ELIGIBLE";
            } else {
                //REV-07: no asset rows is evidence of no assets only with verified, complete coverage
                std::string gap = historyGap(L.cov, a, hdr.height);
                if (!gap.empty() && bad.empty()) {
                    fail("ASSET_UNKNOWN", "no asset record, and " + gap);
                } else {
                    r.json["classification"] = "DGB_ONLY";
                }
            }
            return finish();
        }

        /*
         * ---------- candidate inspection ----------
         */
        struct Inspection {
            Json::Value json{Json::objectValue};
            std::vector<Diag> diags;
            RawTx tx;
            std::vector<std::map<std::string, uint64_t>> outputAssets; //per vout, assetId -> atoms
            std::vector<AssetUTXO> decodedOutputs;                    //REV-15: per vout, as the decoder left it
            getrawtransaction_t data;
            bool decoded = false;
        };

        //builds the decoder's input from the actual bytes plus Core's script decoding; Core's
        //values are compared exactly with the bytes and never used
        getrawtransaction_t candidateData(const RawTx& tx, const Json::Value& decoded, const ExactJson& exact, std::vector<Diag>& diags) {
            getrawtransaction_t d;
            d.txid = tx.txid;
            d.hash = decoded["hash"].asString();
            d.version = tx.version;
            d.locktime = static_cast<int>(tx.locktime);
            d.size = decoded["size"].asUInt();
            d.vsize = decoded["vsize"].asUInt();
            d.weight = decoded["weight"].asUInt();
            d.confirmations = 0;
            d.time = 0;
            d.blocktime = 0;
            for (size_t i = 0; i < tx.vin.size(); i++) {
                vin_t in;
                in.txid = tx.vin[i].prevTxid;
                in.n = tx.vin[i].prevVout;
                in.scriptSig.hex = tx.vin[i].scriptSigHex;
                in.sequence = tx.vin[i].sequence;
                in.txinwitness = tx.vin[i].witness;
                d.vin.push_back(in);
            }
            const ExactJson* exactVout = exact.get("vout");
            if (!decoded["vout"].isArray() || (decoded["vout"].size() != tx.vout.size())) {
                diags.push_back({"DECODE_FALLBACK", "Core's decoded output count differs from the bytes", -1});
            }
            for (size_t i = 0; i < tx.vout.size(); i++) {
                const Json::Value& jv = decoded["vout"][static_cast<Json::ArrayIndex>(i)];
                vout_t out;
                out.n = static_cast<unsigned int>(i);
                out.valueS = tx.vout[i].atoms; //exact, from the bytes
                out.value = static_cast<double>(tx.vout[i].atoms) / 100000000.0; //display only; never compared
                out.scriptPubKey.hex = tx.vout[i].scriptPubKeyHex;
                out.scriptPubKey.type = jv["scriptPubKey"]["type"].asString();
                out.scriptPubKey.assm = jv["scriptPubKey"]["asm"].asString();
                std::string why;
                if (!strictAddresses(jv["scriptPubKey"], out.scriptPubKey.addresses, why)) {
                    diags.push_back({"UNSUPPORTED_SCRIPT", why, static_cast<int>(i)});
                }
                if (jv["scriptPubKey"]["hex"].asString() != tx.vout[i].scriptPubKeyHex) {
                    diags.push_back({"UNSUPPORTED_SCRIPT", "Core's decoded script differs from the bytes", static_cast<int>(i)});
                }
                const ExactJson* ev = (exactVout != nullptr) ? exactVout->at(i) : nullptr;
                if (!exactAmountEquals(ev ? ev->get("value") : nullptr, tx.vout[i].atoms)) {
                    diags.push_back({"AMOUNT_MISMATCH", "Core's decoded value differs from the bytes", static_cast<int>(i)});
                }
                d.vout.push_back(out);
            }
            return d;
        }

        Inspection inspect(Lineage& L, const std::string& hex, const std::vector<Outpoint>& expected,
                           std::vector<Resolved>* preResolved, const std::string& profile) {
            Snapshot& s = L.s;
            const Snapshot::Anchor& a = L.a;
            Inspection ins;
            auto fail = [&ins](const std::string& code, const std::string& msg, int index = -1) { ins.diags.push_back({code, msg, index}); };
            try {
                ins.tx = parseRawTransaction(hex, MAX_RAW_TX_BYTES);
            } catch (const RawTxError& e) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", std::string("rawTransaction: ") + e.what());
            }
            const RawTx& tx = ins.tx;
            ins.json["txid"] = tx.txid;
            ins.json["wtxid"] = tx.wtxid; //REV-18: the exact bytes, witness included
            ins.json["version"] = tx.version;
            ins.json["locktime"] = u64s(tx.locktime);
            ins.json["hasWitness"] = tx.hasWitness;
            ins.json["profile"] = profile;
            ins.json["decoderCommit"] = decoderCommit();

            //inputs: exactly the expected set, in the expected order
            std::set<Outpoint> seen;
            for (const RawTxIn& in: tx.vin) {
                if (!seen.insert(Outpoint{in.prevTxid, in.prevVout}).second) fail("ORDER_MISMATCH", "the transaction spends an outpoint twice");
            }
            bool orderOk = (tx.vin.size() == expected.size());
            for (size_t i = 0; orderOk && (i < expected.size()); i++) {
                orderOk = (tx.vin[i].prevTxid == expected[i].txid) && (tx.vin[i].prevVout == expected[i].vout);
            }
            if (!orderOk) fail("ORDER_MISMATCH", "the transaction's inputs are not exactly expectedInputs in order");
            if (isDigiDollarVersion(tx.version)) fail("UNSUPPORTED_DD_MIX", "the transaction carries DigiByte Core's DigiDollar version marker");

            std::vector<Resolved> resolvedLocal;
            std::vector<Resolved>& resolved = preResolved ? *preResolved : resolvedLocal;
            Json::Value inputsJson(Json::arrayValue);
            uint64_t inAtoms = 0;
            std::map<std::string, uint64_t> inAssets;
            if (ins.diags.empty()) {
                if (!preResolved) {
                    for (size_t i = 0; i < expected.size(); i++) resolved.push_back(resolveOutpoint(L, expected[i], static_cast<int>(i)));
                }
                for (size_t i = 0; i < resolved.size(); i++) {
                    const Resolved& r = resolved[i];
                    inputsJson.append(r.json);
                    for (const Diag& d: r.diags) ins.diags.push_back(d);
                    if (!checked::addMoney(inAtoms, r.atoms, inAtoms)) fail("AMOUNT_OUT_OF_RANGE", "input values exceed DigiByte's monetary range");
                    for (const DigiAsset& asset: r.utxo.assets) {
                        if (!checked::add(inAssets[asset.getAssetId()], asset.getCount(), inAssets[asset.getAssetId()])) {
                            fail("AMOUNT_OUT_OF_RANGE", "input asset quantities overflow", static_cast<int>(i));
                        }
                    }
                    if ((profile == "DGB_ONLY") && r.carriesAssets) fail("PROFILE_MISMATCH", "an input carries DigiAssets; outside the DGB_ONLY profile", static_cast<int>(i));
                }
            }
            ins.json["inputs"] = inputsJson;
            if (!ins.diags.empty()) {
                ins.json["type"] = "REJECTED";
                return ins;
            }

            //outputs: exact values and scripts from the bytes, cross-checked exactly with Core
            CoreExact decoded;
            try {
                Json::Value p = args();
                p.append(hex);
                decoded = coreCallExact("decoderawtransaction", p);
            } catch (const DigiByteException& e) {
                fail("DECODE_FALLBACK", "DigiByte Core cannot decode the transaction: " + e.getMessage());
                ins.json["type"] = "REJECTED";
                return ins;
            }
            if (decoded.json["txid"].asString() != tx.txid) fail("DECODE_FALLBACK", "Core's txid differs from the bytes");
            getrawtransaction_t data = candidateData(tx, decoded.json, decoded.exact, ins.diags);

            //REV-05: every value and the aggregate stay within MAX_MONEY, checked, never wrapped
            uint64_t outAtoms = 0;
            bool outRange = true;
            std::vector<int> nulldata;
            for (size_t i = 0; i < data.vout.size(); i++) {
                const vout_t& o = data.vout[i];
                if (outRange && !checked::addMoney(outAtoms, o.valueS, outAtoms)) {
                    outRange = false;
                    fail("AMOUNT_OUT_OF_RANGE", "output values exceed DigiByte's monetary range (MAX_MONEY) at output " + std::to_string(i), static_cast<int>(i));
                }
                if (o.scriptPubKey.type == "nulldata") {
                    nulldata.push_back(static_cast<int>(i));
                    if (o.valueS != 0) fail("AMOUNT_MISMATCH", "OP_RETURN output carries DGB", static_cast<int>(i));
                    continue;
                }
                if (!recognizedScriptType(o.scriptPubKey.type) || (o.scriptPubKey.addresses.size() != 1)) {
                    fail("UNSUPPORTED_SCRIPT", "output script type " + o.scriptPubKey.type + " is outside the supported profile", static_cast<int>(i));
                } else if (!validateAddressScript(o.scriptPubKey.addresses[0], o.scriptPubKey.hex)) {
                    fail("UNSUPPORTED_SCRIPT", "address does not encode the output script", static_cast<int>(i));
                }
            }
            uint64_t fee = 0;
            bool feeOk = outRange && checked::sub(inAtoms, outAtoms, fee);
            if (outRange && !feeOk) fail("AMOUNT_MISMATCH", "outputs spend " + u64s(outAtoms) + " atoms but inputs hold " + u64s(inAtoms));
            ins.json["feeAtoms"] = feeOk ? Json::Value(u64s(fee)) : Json::Value(Json::nullValue);

            //payload classification under the requested profile (REV-12)
            bool assetInputs = !inAssets.empty();
            std::string type = profile;
            ins.outputAssets.assign(data.vout.size(), {});
            if (profile == "DGB_ONLY") {
                //no asset inputs (checked above) and no OP_RETURN: nothing the historical decoder
                //could read as an issuance, KYC, exchange rate or anything else
                if (!nulldata.empty()) fail("PROFILE_MISMATCH", "an OP_RETURN output is outside the DGB_ONLY profile", nulldata[0]);
            } else {
                if (!assetInputs) fail("PROFILE_MISMATCH", "a DigiAsset transfer needs asset inputs");
                if (nulldata.size() > 1) {
                    fail("DECODE_FALLBACK", "more than one OP_RETURN output; the historical decoder reads only the last");
                } else if (nulldata.empty()) {
                    if (assetInputs) fail("BURN_DETECTED", "asset inputs with no asset payload are destroyed by the historical decoder");
                } else {
                    unsigned char version = 0;
                    unsigned char opcode = 0;
                    BitIO payload;
                    DigiAsset::decodeAssetTxHeader(data, version, opcode, payload);
                    ins.json["opReturn"]["vout"] = nulldata[0];
                    ins.json["opReturn"]["scriptPubKey"] = data.vout[nulldata[0]].scriptPubKey.hex;
                    ins.json["opReturn"]["assetPayloadVersion"] = version;
                    ins.json["opReturn"]["opcode"] = opcode;
                    if (opcode == 0) {
                        if (assetInputs) fail("BURN_DETECTED", "asset inputs with a non-asset OP_RETURN are destroyed by the historical decoder");
                        fail("DECODE_FALLBACK", "the OP_RETURN is not a DigiAsset payload (KYC, exchange, encrypted key and unknown data are outside the profile)");
                    } else if (opcode < 16) {
                        fail("ISSUANCE_DETECTED", "the payload is a DigiAsset issuance");
                    } else if ((opcode >= 0x20) && ((opcode % 16) == 5)) {
                        fail("BURN_DETECTED", "the payload is a DigiAsset burn");
                    } else if (opcode != 0x15) {
                        fail("DECODE_FALLBACK", "unsupported DigiAsset opcode " + std::to_string(opcode));
                    } else if (version != 3) {
                        fail("DECODE_FALLBACK", "only version 3 transfer payloads are supported");
                    }
                }

                //decode with the existing decoder through the candidate entry point, in the
                //verified context of the block it would follow (no silent time 0)
                if (ins.diags.empty()) {
                    std::vector<AssetUTXO> inputUtxos;
                    for (const Resolved& r: resolved) inputUtxos.push_back(r.utxo);
                    uint64_t time = 0;
                    bool context = false;
                    try {
                        Json::Value p = args();
                        p.append(a.hash);
                        Json::Value h = coreCall("getblockheader", p);
                        context = (h["hash"].asString() == a.hash) && (h["height"].asUInt64() == a.height) && h["time"].isIntegral() &&
                                  (h["time"].asUInt64() != 0);
                        time = context ? h["time"].asUInt64() : 0;
                    } catch (const DigiByteException&) {
                        context = false;
                    }
                    if (!context) {
                        fail("CONTEXT_UNAVAILABLE", "the anchor block's verified height and time could not be read; nothing was decoded");
                    } else {
                        ins.json["context"]["height"] = u64s(a.height + 1);
                        ins.json["context"]["time"] = u64s(time);
                        ins.json["context"]["source"] = "anchor block header from DigiByte Core, verified against the committed anchor";
                        try {
                            DigiByteTransaction decodedTx = DigiByteTransaction::decodeCandidate(
                                    data, static_cast<unsigned int>(a.height + 1), time, inputUtxos,
                                    [&s](const std::string& address) { return s.isWatchAddress(address); });
                            const DigiByteTransaction::DecodeDiagnostics& dd = decodedTx.getDecodeDiagnostics();
                            Json::Value flags(Json::objectValue);
                            flags["transferFallback"] = dd.transferFallback;
                            flags["implicitLeftover"] = dd.implicitLeftover;
                            flags["ruleFailure"] = dd.ruleFailure;
                            flags["ruleCheckSkipped"] = dd.ruleCheckSkipped;
                            flags["assetDecodeException"] = dd.assetDecodeException;
                            flags["unintentionalBurn"] = decodedTx.isUnintentionalBurn();
                            flags["issuance"] = decodedTx.isIssuance();
                            flags["burn"] = decodedTx.isBurn(true);
                            ins.json["flags"] = flags;
                            if (dd.transferFallback) fail("DECODE_FALLBACK", "a transfer instruction failed; the historical decoder moves every input asset to the last output");
                            if (dd.implicitLeftover) fail("DECODE_FALLBACK", "input assets not named by any instruction fall to the last output (implicit leftover)");
                            if (dd.ruleFailure || dd.ruleCheckSkipped) fail("UNSUPPORTED_RULE", "asset rules were evaluated");
                            if (dd.assetDecodeException) fail("DECODE_FALLBACK", "the asset payload raised a decoder exception");
                            if (decodedTx.isUnintentionalBurn()) fail("BURN_DETECTED", "the decoder records an unintentional burn");
                            if (!decodedTx.isTransfer(false) || decodedTx.isBurn(true) || decodedTx.isIssuance()) {
                                fail("DECODE_FALLBACK", "the decoder did not classify the transaction as a plain transfer");
                            }
                            std::map<std::string, uint64_t> outAssets;
                            ins.decoded = true;
                            for (unsigned int i = 0; i < decodedTx.getOutputCount(); i++) {
                                AssetUTXO o = decodedTx.getOutput(i);
                                ins.decodedOutputs.push_back(o);
                                for (const DigiAsset& asset: o.assets) {
                                    if (!checked::add(ins.outputAssets[i][asset.getAssetId()], asset.getCount(), ins.outputAssets[i][asset.getAssetId()]) ||
                                        !checked::add(outAssets[asset.getAssetId()], asset.getCount(), outAssets[asset.getAssetId()])) {
                                        fail("AMOUNT_OUT_OF_RANGE", "decoded asset quantities overflow", static_cast<int>(i));
                                    }
                                }
                                //REV-10: assets may only be paid to a script type with a proven asset path
                                if (!o.assets.empty() && !assetOutputType(data.vout[i].scriptPubKey.type)) {
                                    fail("UNSUPPORTED_SCRIPT", "assets paid to script type " + data.vout[i].scriptPubKey.type +
                                                                       ", whose asset spend and recovery are not proven", static_cast<int>(i));
                                }
                            }
                            if (outAssets != inAssets) fail("BURN_DETECTED", "asset quantities on the outputs differ from the inputs");
                        } catch (const std::exception& e) {
                            fail("DECODE_FALLBACK", std::string("decoder refused the transaction: ") + e.what());
                        }
                    }
                }
            }

            Json::Value outputsJson(Json::arrayValue);
            for (size_t i = 0; i < data.vout.size(); i++) {
                Json::Value oj(Json::objectValue);
                oj["n"] = static_cast<Json::UInt>(i);
                oj["scriptPubKey"] = data.vout[i].scriptPubKey.hex;
                oj["scriptType"] = data.vout[i].scriptPubKey.type;
                oj["address"] = (data.vout[i].scriptPubKey.addresses.size() == 1) ? Json::Value(data.vout[i].scriptPubKey.addresses[0]) : Json::Value(Json::nullValue);
                oj["dgbAtoms"] = u64s(data.vout[i].valueS);
                Json::Value aj(Json::arrayValue);
                if (i < ins.outputAssets.size()) {
                    for (const auto& kv: ins.outputAssets[i]) {
                        Json::Value e(Json::objectValue);
                        e["assetId"] = kv.first;
                        e["atoms"] = u64s(kv.second);
                        aj.append(e);
                    }
                }
                oj["assets"] = aj;
                outputsJson.append(oj);
            }
            ins.json["outputs"] = outputsJson;
            ins.json["type"] = ins.diags.empty() ? type : "REJECTED";
            ins.data = data;
            return ins;
        }

        Json::Value finishStatus(Json::Value result, const std::vector<Diag>& diags) {
            result["status"] = diags.empty() ? "OK" : "REJECTED";
            result["diagnostics"] = diagsJson(diags);
            return result;
        }

        /*
         * ---------- methods ----------
         */
        Json::Value indexStatus(Snapshot& s, const Snapshot::Anchor& a, const ChainState& c) {
            Json::Value j(Json::objectValue);
            IndexIdentity id = readIdentity(s);
            j["anchor"] = anchorJson(a, id, c.genesis);
            j["committed"] = a.committed;
            j["rewinds"] = u64s(a.rewinds);
            j["coreTip"]["height"] = u64s(c.tipHeight);
            j["coreTip"]["hash"] = c.tipHash;
            j["indexHeaderHeight"] = u64s(s.headerHeight());
            j["indexHeaderNote"] = "the newest header row can name a block still being processed; only anchor is committed";
            std::string why;
            std::string identity = identityProblem(id, why);
            std::string status;
            if (!identity.empty()) {
                status = identity;
                j["identityProblem"] = why;
            } else if (!a.committed) {
                status = "EMPTY";
            } else if ((c.tipHeight < a.height) || (coreHashAt(a.height) != a.hash)) {
                status = "INDEX_REORG";
            } else if (c.tipHeight > a.height) {
                status = "INDEX_BEHIND";
            } else {
                status = "SYNCED";
            }
            j["indexStatus"] = status;
            j["onActiveChain"] = a.committed && (status != "INDEX_REORG");
            j["behindBy"] = (a.committed && (c.tipHeight >= a.height)) ? Json::Value(u64s(c.tipHeight - a.height)) : Json::Value(Json::nullValue);
            j["fresh"] = (status == "SYNCED");
            j["coverage"] = coverageJson(s, a);
            return j;
        }

        //anchor and Core tip read consistently (bounded retry), for the two unanchored methods
        Json::Value stableIndexStatus(const Json::Value& o, ChainState& cOut) {
            for (int attempt = 0; attempt < 5; attempt++) {
                Snapshot s(dbFile());
                ChainState c = checkNetwork(o, s);
                Snapshot::Anchor a = s.anchor();
                Json::Value status = indexStatus(s, a, c);
                Snapshot again(dbFile());
                Snapshot::Anchor a2 = again.anchor();
                ChainState c2 = chainState();
                if ((a2.generation == a.generation) && (a2.height == a.height) && (a2.hash == a.hash) &&
                    (a2.committed == a.committed) && (c2.tipHash == c.tipHash) &&
                    (readIdentity(again).instance == readIdentity(s).instance)) {
                    cOut = c;
                    return status;
                }
            }
            throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "the index or DigiByte Core kept moving; retry");
        }

        Json::Value capabilities(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis"}, {}, "params[0]");
            ChainState c;
            Json::Value status = stableIndexStatus(o, c);
            NetworkProfile profile = activeProfile();
            Json::Value r(Json::objectValue);
            r["apiVersion"] = API_VERSION;
            r["apiRevision"] = "2.1"; //Phase 03: additive dsasset_inspectgraph, LINEAGE_INCOMPLETE, lineage checkpoints
            r["networkGenesis"] = c.genesis;
            r["coreChain"] = c.chain;
            try {
                r["coreVersion"] = coreCall("getnetworkinfo", args())["subversion"].asString();
            } catch (...) {
                r["coreVersion"] = Json::Value(Json::nullValue);
            }
            r["profile"] = profile.name;
            r["assetStartHeight"] = u64s(profile.assetStartHeight);
            r["decoderCommit"] = decoderCommit();
            r["decoderSemantics"] = DECODER_SEMANTICS;
            r["schemaVersion"] = SCHEMA_VERSION;
            r["supportedAssetProfile"] = ASSET_PROFILE;
            Json::Value ip(Json::arrayValue);
            ip.append("DGB_ONLY");
            ip.append("DIGIASSET_TRANSFER");
            r["inspectionProfiles"] = ip;
            Json::Value f(Json::objectValue);
            f["resolvePrevouts"] = true;
            f["prepareTransfer"] = true;
            f["inspectTransaction"] = true;
            f["evidence"] = true;
            f["lineageReplay"] = true;
            f["issuanceReplay"] = true;
            f["lineageCheckpoints"] = g_lineageCheckpoints.load();
            f["inspectGraph"] = true;
            f["prepareCandidateParents"] = true;  //REV-15: pre-signed children of an unconfirmed parent
            f["prepareTiming"] = true;            //Phase 03: lockTime / per-input sequences
            f["issuance"] = false;
            f["burn"] = false;
            f["assetRules"] = false;
            f["digiDollar"] = false;
            f["mixedDigiAssetDigiDollar"] = false;
            f["unconfirmedInputs"] = false;
            f["walletSelection"] = false;
            f["funding"] = false;
            f["signing"] = false;
            f["broadcast"] = false;
            f["reservations"] = false;
            f["productionNetworks"] = false;
            r["features"] = f;
            //REV-10: recognized is not proven; nothing here is claimed for funded contracts
            Json::Value st(Json::objectValue);
            for (const auto& kv: scriptCapabilities()) {
                Json::Value e(Json::objectValue);
                e["recognized"] = kv.second.recognized;
                e["dgbInputs"] = kv.second.dgbInputs;
                e["dgbOutputs"] = kv.second.dgbOutputs;
                e["assetInputs"] = kv.second.assetInputs;
                e["assetOutputs"] = kv.second.assetOutputs;
                e["recovery"] = kv.second.recovery;
                e["contractFunding"] = kv.second.contractFunding;
                e["experimental"] = kv.second.experimental;
                if (kv.second.experimental) e["enabledBy"] = "dsassetexperimentalassetscripts (regtest lab only)";
                st[kv.first] = e;
            }
            r["scriptTypes"] = st;
            r["scriptTypesNote"] = "assetOutputs = receiving assets, assetInputs = spending assets; true without experimental only where native "
                                   "regtest evidence proves the path; experimental paths are enabled one type and direction at a time in a "
                                   "regtest lab; recovery and contractFunding are contract-profile properties proven by DigiScript evidence, "
                                   "never by this node";
            r["lineage"]["checkpoints"] = g_lineageCheckpoints.load() ? "enabled (separate file beside chain.db)" : "disabled";
            r["lineage"]["maxNewTransactionsPerRequest"] = u64s(MAX_LINEAGE_TXS);
            r["lineage"]["maxVisitedPerRequest"] = u64s(MAX_LINEAGE_NODES);
            Json::Value l(Json::objectValue);
            l["maxBodyBytes"] = u64s(MAX_BODY_BYTES);
            l["maxOutpoints"] = u64s(MAX_OUTPOINTS);
            l["maxPlanOutputs"] = u64s(MAX_PLAN_OUTPUTS);
            l["maxAssetsPerOutput"] = u64s(MAX_ASSETS_PER_OUTPUT);
            l["maxRawTransactionBytes"] = u64s(MAX_RAW_TX_BYTES);
            l["maxLineageTransactions"] = u64s(MAX_LINEAGE_TXS);
            l["maxMoneyAtoms"] = u64s(checked::MAX_MONEY);
            l["assetCarrierAtoms"] = u64s(DigiAssetConstants::DIGIBYTE_DUST);
            r["limits"] = l;
            r["index"] = status;
            r["trust"] = "local DigiAssetWindows index evidence; not a proof of consensus-enforced DigiAsset validity";
            return finishStatus(r, {});
        }

        Json::Value getIndexAnchor(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis"}, {}, "params[0]");
            ChainState c;
            Json::Value r = stableIndexStatus(o, c);
            r["networkGenesis"] = c.genesis;
            r["decoderCommit"] = decoderCommit();
            return finishStatus(r, {});
        }

        Json::Value resolvePrevouts(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "outpoints"}, {}, "params[0]");
            std::vector<Outpoint> outpoints = outpointList(o["outpoints"], "outpoints");
            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], s, a, c);
            Lineage L(s, a);
            std::vector<Diag> diags;
            Json::Value outs(Json::arrayValue);
            for (size_t i = 0; i < outpoints.size(); i++) {
                Resolved r = resolveOutpoint(L, outpoints[i], static_cast<int>(i));
                outs.append(r.json);
                diags.insert(diags.end(), r.diags.begin(), r.diags.end());
            }
            requireUnchanged(s, a, c);
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a, readIdentity(s), c.genesis);
            r["coverage"] = coverageJson(s, a);
            r["outputs"] = outs;
            r["decoderCommit"] = decoderCommit();
            return finishStatus(r, diags);
        }

        std::string inspectionProfile(const Json::Value& v) {
            if (!v.isString() || ((v.asString() != "DGB_ONLY") && (v.asString() != "DIGIASSET_TRANSFER"))) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "profile must be \"DGB_ONLY\" or \"DIGIASSET_TRANSFER\"");
            }
            return v.asString();
        }

        Json::Value inspectTransaction(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "rawTransaction", "expectedInputs", "profile"}, {}, "params[0]");
            std::string profile = inspectionProfile(o["profile"]);
            std::vector<Outpoint> expected = outpointList(o["expectedInputs"], "expectedInputs");
            if (!o["rawTransaction"].isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "rawTransaction must be a hex string");
            std::string hex = o["rawTransaction"].asString();
            if ((hex.size() > 2 * MAX_RAW_TX_BYTES) || !isLowerHex(hex)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "rawTransaction must be lowercase hex of at most " + u64s(MAX_RAW_TX_BYTES) + " bytes");
            }
            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], s, a, c);
            Lineage L(s, a);
            Inspection ins = inspect(L, hex, expected, nullptr, profile);
            requireUnchanged(s, a, c);
            ins.json["anchor"] = anchorJson(a, readIdentity(s), c.genesis);
            ins.json["networkGenesis"] = c.genesis;
            return finishStatus(ins.json, ins.diags);
        }

        /*
         * ---------- candidate graph inspection (REV-15) ----------
         *
         * A funding transaction and the transactions that would spend its outputs (recovery,
         * settlement), none of them broadcast.  Confirmed root inputs are resolved exactly as
         * dsasset_resolveprevouts does (lineage included).  Every transaction is decoded from its
         * own bytes by the existing decoder; an input that spends an earlier transaction of the
         * graph takes that transaction's DECODED outputs (never a caller's allocation) and is
         * labelled hypothetical.  Nothing is written to chain.db and hypothetical outputs never
         * become DA_ELIGIBLE.  A child is bound to its parent's exact txid: if the funding bytes
         * change, the child's input no longer resolves.  Parents must have a txid that cannot change
         * when signed (every input spends a witness program).  Once a parent is confirmed, its
         * outputs are resolved from the index instead and must equal the hypothetical decode.
         */
        constexpr size_t MAX_GRAPH_TRANSACTIONS = 16;
        constexpr size_t MAX_CANDIDATE_PARENTS = 4;

        bool witnessProgram(const std::string& scriptHex) {
            if ((scriptHex.size() == 44) && (scriptHex.compare(0, 4, "0014") == 0)) return true; //P2WPKH
            if ((scriptHex.size() == 68) && (scriptHex.compare(0, 4, "0020") == 0)) return true; //P2WSH
            if ((scriptHex.size() == 68) && (scriptHex.compare(0, 4, "5120") == 0)) return true; //P2TR
            return false;
        }

        //REV-15: an input produced by an unconfirmed candidate transaction, built only from that
        //transaction's decode by the existing decoder; never DA_ELIGIBLE, never written anywhere
        Resolved hypotheticalInput(const Inspection& pi, size_t pk, const Outpoint& op, int index) {
            Resolved r;
            r.json["txid"] = op.txid;
            r.json["vout"] = op.vout;
            r.json["hypothetical"] = true;
            r.json["producedBy"] = static_cast<Json::UInt>(pk);
            if (!pi.diags.empty()) {
                r.diags.push_back({"GRAPH_PARENT_REJECTED", "parent transaction " + std::to_string(pk) + " was rejected; its outputs are not usable", index});
            }
            if (op.vout >= pi.tx.vout.size()) {
                r.diags.push_back({"PREVOUT_UNKNOWN", "graph transaction " + std::to_string(pk) + " has no output " + std::to_string(op.vout), index});
                return r;
            }
            const RawTxOut& pout = pi.tx.vout[op.vout];
            r.atoms = pout.atoms;
            r.script = pout.scriptPubKeyHex;
            r.utxo.txid = op.txid;
            r.utxo.vout = static_cast<uint16_t>(op.vout);
            r.utxo.digibyte = pout.atoms;
            if (op.vout < pi.data.vout.size() && (pi.data.vout[op.vout].scriptPubKey.addresses.size() == 1)) {
                r.utxo.address = pi.data.vout[op.vout].scriptPubKey.addresses[0];
            }
            if (pi.decoded && (op.vout < pi.decodedOutputs.size())) r.utxo.assets = pi.decodedOutputs[op.vout].assets;
            r.carriesAssets = !r.utxo.assets.empty();
            std::string type = (op.vout < pi.data.vout.size()) ? pi.data.vout[op.vout].scriptPubKey.type : "";
            r.json["dgbAtoms"] = u64s(pout.atoms);
            r.json["scriptPubKey"] = pout.scriptPubKeyHex;
            r.json["scriptType"] = type;
            r.json["classification"] = r.carriesAssets ? "HYPOTHETICAL_DA" : "HYPOTHETICAL_DGB";
            Json::Value aj(Json::arrayValue);
            for (const DigiAsset& da: r.utxo.assets) {
                Json::Value e(Json::objectValue);
                e["assetId"] = da.getAssetId();
                e["atoms"] = u64s(da.getCount());
                aj.append(e);
            }
            r.json["assets"] = aj;
            if (r.carriesAssets && !assetInputType(type)) {
                r.diags.push_back({"UNSUPPORTED_SCRIPT", "spending assets from script type " + type + " is outside the enabled profile", index});
            }
            if (pout.scriptPubKeyHex.size() >= 2 && pout.scriptPubKeyHex.compare(0, 2, "6a") == 0) {
                r.diags.push_back({"PREVOUT_UNKNOWN", "input spends an OP_RETURN output", index});
            }
            return r;
        }

        Json::Value inspectGraph(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "transactions"}, {}, "params[0]");
            const Json::Value& txs = o["transactions"];
            if (!txs.isArray() || (txs.size() == 0) || (txs.size() > MAX_GRAPH_TRANSACTIONS)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "transactions must hold 1-" + u64s(MAX_GRAPH_TRANSACTIONS) + " entries");
            }
            struct Node {
                std::string hex;
                std::string profile;
                std::vector<Outpoint> expected;
                RawTx tx;
            };
            std::vector<Node> nodes;
            std::map<std::string, size_t> byTxid;
            for (Json::ArrayIndex i = 0; i < txs.size(); i++) {
                const Json::Value& t = txs[i];
                std::string where = "transactions[" + std::to_string(i) + "]";
                if (!t.isObject()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " must be an object");
                requireKeys(t, {"rawTransaction", "expectedInputs", "profile"}, {}, where);
                Node n;
                n.profile = inspectionProfile(t["profile"]);
                n.expected = outpointList(t["expectedInputs"], where + ".expectedInputs");
                if (!t["rawTransaction"].isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction must be a hex string");
                n.hex = t["rawTransaction"].asString();
                if ((n.hex.size() > 2 * MAX_RAW_TX_BYTES) || !isLowerHex(n.hex)) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction must be lowercase hex of at most " + u64s(MAX_RAW_TX_BYTES) + " bytes");
                }
                try {
                    n.tx = parseRawTransaction(n.hex, MAX_RAW_TX_BYTES);
                } catch (const RawTxError& e) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction: " + e.what());
                }
                if (byTxid.count(n.tx.txid)) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " repeats transaction " + n.tx.txid);
                byTxid[n.tx.txid] = i;
                nodes.push_back(n);
            }

            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], s, a, c);
            Lineage L(s, a);

            std::vector<Inspection> done;
            std::vector<bool> parentConfirmed(nodes.size(), false);
            std::vector<Diag> diags;
            Json::Value list(Json::arrayValue);
            std::map<Outpoint, std::vector<size_t>> spenders;
            for (size_t k = 0; k < nodes.size(); k++) {
                const Node& n = nodes[k];
                std::vector<Diag> local;
                auto fail = [&local](const std::string& code, const std::string& msg, int index = -1) { local.push_back({code, msg, index}); };
                //is this transaction already confirmed? then children use the index, not the hypothesis
                Json::Value known;
                try {
                    Json::Value p = args();
                    p.append(n.tx.txid);
                    p.append(true);
                    known = coreCall("getrawtransaction", p);
                    parentConfirmed[k] = known.isMember("blockhash") && (known["confirmations"].asInt() >= 1);
                } catch (const DigiByteException&) {
                    parentConfirmed[k] = false;
                }
                if (parentConfirmed[k]) {
                    //REV-15: a graph transaction that is already confirmed is not re-inspected as a
                    //candidate (its own inputs are spent by itself).  It must be the exact transaction
                    //the graph names (txid), spend exactly expectedInputs, and be in the verified
                    //lineage: verifyCreator re-decodes it at its block with the existing decoder and
                    //requires decode == index.  Its outputs are then what the index holds.
                    Inspection ins;
                    ins.tx = n.tx;
                    ins.json["txid"] = n.tx.txid;
                    ins.json["wtxid"] = n.tx.wtxid;
                    ins.json["type"] = "CONFIRMED";
                    ins.json["profile"] = n.profile;
                    ins.outputAssets.assign(n.tx.vout.size(), {});

                    //REV-18 (a): exact signed identity.  The txid does not commit to the witness, so a
                    //confirmed transaction with the graph's txid may carry other signatures or another
                    //spending path.  Only the exact bytes (wtxid) prove that THESE bytes confirmed.
                    std::string confirmedHex = known["hex"].isString() ? known["hex"].asString() : "";
                    std::string confirmedWtxid;
                    try {
                        confirmedWtxid = parseRawTransaction(confirmedHex, MAX_RAW_TX_BYTES).wtxid;
                    } catch (const RawTxError& e) {
                        fail("DECODE_FALLBACK", std::string("DigiByte Core's confirmed bytes do not parse: ") + e.what());
                    }
                    ins.json["confirmedWtxid"] = confirmedWtxid;
                    if (!confirmedWtxid.empty() && (confirmedWtxid != n.tx.wtxid)) {
                        fail("WITNESS_MISMATCH", "a transaction with txid " + n.tx.txid + " is confirmed, but with different witness data (wtxid " +
                                                         confirmedWtxid + ", graph " + n.tx.wtxid + "): these signatures and this spending path were not confirmed");
                    }

                    //REV-18 (b): DigiDollar is outside every inspection profile, confirmed or not
                    if (isDigiDollarVersion(n.tx.version) || known.isMember("digidollar")) {
                        fail("UNSUPPORTED_DD_MIX", "the confirmed transaction carries DigiByte Core's DigiDollar version marker");
                    }
                    for (const Outpoint& op: n.expected) {
                        if (s.digiDollarOutpoint(op.txid, op.vout)) fail("UNSUPPORTED_DD_MIX", "the index records input " + op.txid + ":" + std::to_string(op.vout) + " as a DigiDollar output or vault");
                    }
                    Json::Value edges(Json::arrayValue);
                    bool orderOk = (n.tx.vin.size() == n.expected.size());
                    for (size_t i = 0; i < n.expected.size(); i++) {
                        const Outpoint& op = n.expected[i];
                        spenders[op].push_back(k);
                        if (orderOk) orderOk = (n.tx.vin[i].prevTxid == op.txid) && (n.tx.vin[i].prevVout == op.vout);
                        Json::Value edge(Json::objectValue);
                        edge["input"] = static_cast<Json::UInt>(i);
                        edge["txid"] = op.txid;
                        edge["vout"] = op.vout;
                        edge["source"] = "SPENT_BY_THIS_CONFIRMED_TRANSACTION";
                        auto parent = byTxid.find(op.txid);
                        if (parent != byTxid.end()) {
                            edge["parent"] = static_cast<Json::UInt>(parent->second);
                            if (parent->second >= k) {
                                fail("GRAPH_INVALID", "input " + std::to_string(i) + " spends a later or the same graph transaction", static_cast<int>(i));
                            } else {
                                //REV-18 (c): a rejected parent poisons its children, confirmed or not, and a
                                //confirmed child of an unconfirmed graph parent is an inconsistent graph
                                if (!done[parent->second].diags.empty()) {
                                    fail("GRAPH_PARENT_REJECTED", "parent transaction " + std::to_string(parent->second) + " was rejected; its outputs are not usable", static_cast<int>(i));
                                }
                                if (!parentConfirmed[parent->second]) {
                                    fail("GRAPH_INCONSISTENT", "the confirmed transaction spends graph transaction " + std::to_string(parent->second) + ", which DigiByte Core does not report confirmed",
                                         static_cast<int>(i));
                                }
                            }
                        }
                        edges.append(edge);
                    }
                    if (!orderOk) fail("ORDER_MISMATCH", "the confirmed transaction's inputs are not exactly expectedInputs in order");
                    bool createsAssets = false;
                    for (const Snapshot::UtxoRow& row: s.rowsCreatedBy(n.tx.txid)) {
                        if (!row.hasAout) {
                            //REV-18 (d): the index's DGB amount must be the exact amount in the bytes
                            if ((row.vout >= n.tx.vout.size()) || (row.amount != n.tx.vout[row.vout].atoms)) {
                                fail("AMOUNT_MISMATCH", "indexed DGB amount of " + n.tx.txid + ":" + std::to_string(row.vout) + " differs from the transaction bytes");
                            }
                            continue;
                        }
                        createsAssets = true;
                        Snapshot::AssetRow ar;
                        if ((row.vout >= ins.outputAssets.size()) || !s.asset(row.assetIndex, ar)) {
                            fail("ASSET_UNKNOWN", "indexed row of " + n.tx.txid + ":" + std::to_string(row.vout) + " names no known asset or output");
                            continue;
                        }
                        uint64_t& slot = ins.outputAssets[row.vout][ar.assetId];
                        if (!checked::add(slot, row.amount, slot)) fail("AMOUNT_OVERFLOW", "indexed allocation overflows");
                    }
                    if (createsAssets) {
                        std::string why = verifyCreator(L, n.tx.txid);
                        if (!why.empty()) {
                            bool incomplete = why.rfind(LINEAGE_INCOMPLETE_PREFIX, 0) == 0;
                            fail(incomplete ? "LINEAGE_INCOMPLETE" : "LINEAGE_UNVERIFIED", incomplete ? why.substr(std::string(LINEAGE_INCOMPLETE_PREFIX).size()) : why);
                        }
                    } else {
                        //no asset rows: evidence of "no assets" only within verified coverage (REV-07)
                        for (const Snapshot::UtxoRow& row: s.rowsSpentBy(n.tx.txid)) {
                            if (row.hasAout) {
                                fail("BURN_DETECTED", "the confirmed transaction spent indexed assets and created none");
                                break;
                            }
                        }
                        try {
                            Json::Value p = args();
                            p.append(n.tx.txid);
                            p.append(true);
                            Json::Value raw = coreCall("getrawtransaction", p);
                            VerifiedHeader hdr;
                            std::string code;
                            std::string bad = verifiedBlock(s, a, L.cov, raw["blockhash"].asString(), hdr, code);
                            if (!bad.empty()) fail(code, bad);
                        } catch (const DigiByteException& e) {
                            fail("PREVOUT_UNKNOWN", "DigiByte Core no longer reports " + n.tx.txid + ": " + e.getMessage());
                        }
                    }
                    //REV-18 (e): the requested profile applies to a confirmed transaction exactly as to a
                    //candidate.  Asset inputs and outputs come from the verified index, the payload from
                    //the bytes, read by the historical decoder's own header reader.
                    bool spendsAssets = false;
                    for (const Snapshot::UtxoRow& row: s.rowsSpentBy(n.tx.txid)) {
                        if (row.hasAout) spendsAssets = true;
                    }
                    std::vector<int> nulldata;
                    getrawtransaction_t hdrData;
                    hdrData.version = n.tx.version;
                    for (size_t v = 0; v < n.tx.vout.size(); v++) {
                        vout_t vo;
                        vo.n = static_cast<unsigned int>(v);
                        vo.valueS = n.tx.vout[v].atoms;
                        vo.scriptPubKey.hex = n.tx.vout[v].scriptPubKeyHex;
                        bool isNull = (vo.scriptPubKey.hex.size() >= 2) && (vo.scriptPubKey.hex.compare(0, 2, "6a") == 0);
                        vo.scriptPubKey.type = isNull ? "nulldata" : "nonstandard";
                        if (isNull) nulldata.push_back(static_cast<int>(v));
                        hdrData.vout.push_back(vo);
                    }
                    if (n.profile == "DGB_ONLY") {
                        if (spendsAssets) fail("PROFILE_MISMATCH", "the confirmed transaction spent DigiAssets; outside the DGB_ONLY profile");
                        if (createsAssets) fail("PROFILE_MISMATCH", "the confirmed transaction created DigiAsset outputs; outside the DGB_ONLY profile");
                        if (!nulldata.empty()) fail("PROFILE_MISMATCH", "an OP_RETURN output is outside the DGB_ONLY profile", nulldata[0]);
                    } else {
                        if (!spendsAssets) fail("PROFILE_MISMATCH", "a DigiAsset transfer needs asset inputs; the confirmed transaction spent none");
                        if (nulldata.size() > 1) {
                            fail("DECODE_FALLBACK", "more than one OP_RETURN output; the historical decoder reads only the last");
                        } else if (nulldata.empty()) {
                            if (spendsAssets) fail("BURN_DETECTED", "asset inputs with no asset payload are destroyed by the historical decoder");
                        } else {
                            unsigned char version = 0;
                            unsigned char opcode = 0;
                            BitIO payload;
                            DigiAsset::decodeAssetTxHeader(hdrData, version, opcode, payload);
                            ins.json["opReturn"]["vout"] = nulldata[0];
                            ins.json["opReturn"]["assetPayloadVersion"] = version;
                            ins.json["opReturn"]["opcode"] = opcode;
                            if (opcode == 0) {
                                fail("DECODE_FALLBACK", "the OP_RETURN is not a DigiAsset payload (outside the transfer profile)");
                            } else if (opcode < 16) {
                                fail("ISSUANCE_DETECTED", "the confirmed payload is a DigiAsset issuance; outside the transfer profile");
                            } else if ((opcode >= 0x20) && ((opcode % 16) == 5)) {
                                fail("BURN_DETECTED", "the confirmed payload is a DigiAsset burn");
                            } else if (opcode != 0x15) {
                                fail("DECODE_FALLBACK", "unsupported DigiAsset opcode " + std::to_string(opcode));
                            } else if (version != 3) {
                                fail("DECODE_FALLBACK", "only version 3 transfer payloads are supported");
                            }
                        }
                    }

                    Json::Value outs(Json::arrayValue);
                    for (size_t v = 0; v < ins.outputAssets.size(); v++) {
                        Json::Value oj(Json::objectValue);
                        oj["n"] = static_cast<Json::UInt>(v);
                        oj["dgbAtoms"] = u64s(n.tx.vout[v].atoms);
                        oj["scriptPubKey"] = n.tx.vout[v].scriptPubKeyHex;
                        Json::Value aj(Json::arrayValue);
                        for (const auto& kv: ins.outputAssets[v]) {
                            Json::Value e(Json::objectValue);
                            e["assetId"] = kv.first;
                            e["atoms"] = u64s(kv.second);
                            aj.append(e);
                        }
                        oj["assets"] = aj;
                        outs.append(oj);
                    }
                    ins.json["outputs"] = outs;
                    ins.diags = local;
                    if (!ins.diags.empty()) ins.json["type"] = "REJECTED";
                    ins.json["index"] = static_cast<Json::UInt>(k);
                    ins.json["edges"] = edges;
                    ins.json["confirmed"] = true;
                    ins.json["locktime"] = u64s(n.tx.locktime);
                    ins.json["outputsAre"] = "CONFIRMED (verified lineage; allocations from the index; DGB amounts and scripts from the exact confirmed bytes)";
                    ins.json["diagnostics"] = diagsJson(ins.diags);
                    ins.json["status"] = ins.diags.empty() ? "OK" : "REJECTED";
                    for (const Diag& d: ins.diags) diags.push_back({d.code, "transaction " + std::to_string(k) + ": " + d.message, static_cast<int>(k)});
                    list.append(ins.json);
                    done.push_back(ins);
                    continue;
                }
                //resolve each input: confirmed root, earlier graph transaction, or nothing (dangling)
                std::vector<Resolved> resolved;
                Json::Value edges(Json::arrayValue);
                for (size_t i = 0; i < n.expected.size(); i++) {
                    const Outpoint& op = n.expected[i];
                    spenders[op].push_back(k);
                    auto parent = byTxid.find(op.txid);
                    Json::Value edge(Json::objectValue);
                    edge["input"] = static_cast<Json::UInt>(i);
                    edge["txid"] = op.txid;
                    edge["vout"] = op.vout;
                    if (parent == byTxid.end() || parentConfirmed[parent == byTxid.end() ? 0 : parent->second]) {
                        if ((parent != byTxid.end()) && (parent->second >= k)) {
                            fail("GRAPH_INVALID", "input " + std::to_string(i) + " spends a later or the same graph transaction", static_cast<int>(i));
                            resolved.push_back(Resolved{});
                            continue;
                        }
                        Resolved r = resolveOutpoint(L, op, static_cast<int>(i));
                        edge["source"] = (parent == byTxid.end()) ? "CONFIRMED_ROOT" : "CONFIRMED_GRAPH_PARENT";
                        if (parent != byTxid.end()) {
                            edge["parent"] = static_cast<Json::UInt>(parent->second);
                            //the index must hold exactly what the parent's hypothetical decode predicted
                            const Inspection& pi = done[parent->second];
                            if (!pi.diags.empty()) {
                                fail("GRAPH_PARENT_REJECTED", "parent transaction " + std::to_string(parent->second) + " was rejected; its outputs are not usable", static_cast<int>(i));
                            }
                            std::map<std::string, uint64_t> predicted;
                            if (op.vout < pi.outputAssets.size()) predicted = pi.outputAssets[op.vout];
                            std::map<std::string, uint64_t> actual;
                            for (const DigiAsset& da: r.utxo.assets) actual[da.getAssetId()] += da.getCount();
                            if (predicted != actual) fail("GRAPH_ALLOCATION_MISMATCH", "the confirmed allocation of " + op.txid + ":" + std::to_string(op.vout) + " differs from its candidate decode", static_cast<int>(i));
                        }
                        resolved.push_back(r);
                        edges.append(edge);
                        continue;
                    }
                    size_t pk = parent->second;
                    edge["source"] = "HYPOTHETICAL";
                    edge["parent"] = static_cast<Json::UInt>(pk);
                    edges.append(edge);
                    if (pk >= k) {
                        fail("GRAPH_INVALID", "input " + std::to_string(i) + " spends a later or the same graph transaction", static_cast<int>(i));
                        resolved.push_back(Resolved{});
                        continue;
                    }
                    resolved.push_back(hypotheticalInput(done[pk], pk, op, static_cast<int>(i)));
                }
                //a parent whose txid could change when signed cannot anchor its children
                for (const Json::Value& e: edges) {
                    if (e["source"].asString() != "HYPOTHETICAL") continue;
                    size_t pk = e["parent"].asUInt();
                    if (pk >= k) continue;
                    for (size_t q = 0; q < done[pk].json["inputs"].size(); q++) {
                        const Json::Value& pin = done[pk].json["inputs"][static_cast<Json::ArrayIndex>(q)];
                        if (!witnessProgram(pin["scriptPubKey"].asString())) {
                            fail("GRAPH_UNSTABLE_PARENT", "graph transaction " + std::to_string(pk) + " spends a non-witness output, so its txid changes when it is signed",
                                 e["input"].asInt());
                            break;
                        }
                    }
                }
                Inspection ins;
                if (local.empty()) {
                    ins = inspect(L, n.hex, n.expected, &resolved, n.profile);
                } else {
                    ins.tx = n.tx;
                    ins.json["txid"] = n.tx.txid;
                    ins.json["type"] = "REJECTED";
                }
                ins.diags.insert(ins.diags.begin(), local.begin(), local.end());
                if (!ins.diags.empty()) ins.json["type"] = "REJECTED";
                ins.json["index"] = static_cast<Json::UInt>(k);
                ins.json["edges"] = edges;
                ins.json["confirmed"] = static_cast<bool>(parentConfirmed[k]);
                ins.json["locktime"] = u64s(n.tx.locktime);
                Json::Value seq(Json::arrayValue);
                Json::Value signedIn(Json::arrayValue);
                for (const RawTxIn& in: n.tx.vin) {
                    seq.append(static_cast<Json::UInt>(in.sequence));
                    signedIn.append(!in.witness.empty() || !in.scriptSigHex.empty());
                }
                ins.json["sequences"] = seq;
                ins.json["inputsCarrySignatureData"] = signedIn;
                ins.json["outputsAre"] = parentConfirmed[k] ? "CONFIRMED (resolve through the index)" : "HYPOTHETICAL (never DA_ELIGIBLE, never in chain.db)";
                Json::Value dj = diagsJson(ins.diags);
                ins.json["diagnostics"] = dj;
                ins.json["status"] = ins.diags.empty() ? "OK" : "REJECTED";
                for (const Diag& d: ins.diags) diags.push_back({d.code, "transaction " + std::to_string(k) + ": " + d.message, static_cast<int>(k)});
                list.append(ins.json);
                done.push_back(ins);
            }
            Json::Value conflicts(Json::arrayValue);
            for (const auto& kv: spenders) {
                if (kv.second.size() < 2) continue;
                Json::Value g(Json::objectValue);
                g["txid"] = kv.first.txid;
                g["vout"] = kv.first.vout;
                Json::Value m(Json::arrayValue);
                for (size_t k: kv.second) m.append(static_cast<Json::UInt>(k));
                g["alternatives"] = m;
                conflicts.append(g);
            }
            requireUnchanged(s, a, c);
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a, readIdentity(s), c.genesis);
            r["decoderCommit"] = decoderCommit();
            r["transactions"] = list;
            r["conflictGroups"] = conflicts;
            r["note"] = "candidate graph: decoded from bytes only; hypothetical outputs are not confirmed UTXOs and nothing was written to the index; "
                        "a valid graph is not funding readiness (exact funding confirmation depth is checked separately)";
            return finishStatus(r, diags);
        }

        struct Timing {
            bool any = false;
            bool setLock = false;
            uint32_t lockTime = 0;
            std::vector<uint32_t> sequences; //empty: unchanged
        };

        Timing timingParams(const Json::Value& o, size_t nInputs) {
            Timing t;
            if (o.isMember("lockTime")) {
                const Json::Value& v = o["lockTime"];
                if (!v.isIntegral() || !v.isUInt() || (v.asUInt64() > 0xffffffffULL)) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "lockTime must be an integer 0-4294967295");
                }
                t.setLock = true;
                t.lockTime = static_cast<uint32_t>(v.asUInt64());
                t.any = true;
            }
            if (o.isMember("sequences")) {
                const Json::Value& v = o["sequences"];
                if (!v.isArray() || (v.size() != nInputs)) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "sequences must hold exactly one value per input");
                }
                for (Json::ArrayIndex i = 0; i < v.size(); i++) {
                    if (!v[i].isIntegral() || !v[i].isUInt() || (v[i].asUInt64() > 0xffffffffULL)) {
                        throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "sequences[" + std::to_string(i) + "] must be an integer 0-4294967295");
                    }
                    t.sequences.push_back(static_cast<uint32_t>(v[i].asUInt64()));
                }
                t.any = true;
            }
            return t;
        }

        std::string le32hex(uint32_t v) {
            static const char* d = "0123456789abcdef";
            std::string h;
            for (int b = 0; b < 4; b++) {
                uint8_t x = static_cast<uint8_t>(v >> (8 * b));
                h += d[x >> 4];
                h += d[x & 15];
            }
            return h;
        }

        //sets nLockTime / nSequence in an UNSIGNED, witness-free serialization whose scriptSigs
        //are all empty (what the builder produces); anything else is refused
        std::string applyTiming(const std::string& hex, const Timing& t) {
            RawTx tx = parseRawTransaction(hex, MAX_RAW_TX_BYTES);
            if (tx.hasWitness) throw std::runtime_error("unsigned transaction unexpectedly carries a witness");
            if (tx.vin.size() >= 0xfd) throw std::runtime_error("too many inputs");
            for (const RawTxIn& in: tx.vin) {
                if (!in.scriptSigHex.empty()) throw std::runtime_error("unsigned transaction unexpectedly carries a scriptSig");
            }
            std::string h = hex;
            //version(8) count(2) then 82 hex chars per input: txid 64, vout 8, empty script 2, sequence 8
            for (size_t i = 0; i < t.sequences.size(); i++) {
                size_t at = 8 + 2 + i * 82 + 74;
                h.replace(at, 8, le32hex(t.sequences[i]));
            }
            if (t.setLock) h.replace(h.size() - 8, 8, le32hex(t.lockTime));
            RawTx check = parseRawTransaction(h, MAX_RAW_TX_BYTES);
            if (check.vin.size() != tx.vin.size() || check.vout.size() != tx.vout.size()) throw std::runtime_error("timing edit changed the structure");
            for (size_t i = 0; i < check.vin.size(); i++) {
                if (check.vin[i].prevTxid != tx.vin[i].prevTxid || check.vin[i].prevVout != tx.vin[i].prevVout) throw std::runtime_error("timing edit changed an outpoint");
                uint32_t want = (i < t.sequences.size()) ? t.sequences[i] : tx.vin[i].sequence;
                if (check.vin[i].sequence != want) throw std::runtime_error("timing edit did not set the sequence");
            }
            for (size_t i = 0; i < check.vout.size(); i++) {
                if (check.vout[i].atoms != tx.vout[i].atoms || check.vout[i].scriptPubKeyHex != tx.vout[i].scriptPubKeyHex) throw std::runtime_error("timing edit changed an output");
            }
            if (check.locktime != (t.setLock ? t.lockTime : tx.locktime)) throw std::runtime_error("timing edit did not set nLockTime");
            return h;
        }

        Json::Value prepareTransfer(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "inputs", "outputs"}, {"lockTime", "sequences", "candidateParents"}, "params[0]");
            std::vector<Outpoint> inputs = outpointList(o["inputs"], "inputs");
            //Phase 03: contract spends need nLockTime (CLTV) and per-input nSequence (CSV, and a
            //non-final sequence for CLTV).  Optional; when absent the builder's bytes are unchanged.
            Timing timing = timingParams(o, inputs.size());
            //REV-15: a pre-signed child (e.g. a recovery) spends outputs of an UNCONFIRMED parent.
            //candidateParents carries those parents' exact bytes; their outputs are decoded by the
            //existing decoder and used hypothetically (never DA_ELIGIBLE, never written anywhere).
            struct Candidate {
                std::string hex;
                std::string profile;
                RawTx tx;
            };
            std::vector<Candidate> candidates;
            if (o.isMember("candidateParents")) {
                const Json::Value& cp = o["candidateParents"];
                if (!cp.isArray() || (cp.size() == 0) || (cp.size() > MAX_CANDIDATE_PARENTS)) {
                    throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "candidateParents must hold 1-" + u64s(MAX_CANDIDATE_PARENTS) + " transactions");
                }
                std::set<std::string> seenParents;
                for (Json::ArrayIndex i = 0; i < cp.size(); i++) {
                    std::string where = "candidateParents[" + std::to_string(i) + "]";
                    if (!cp[i].isObject()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " must be an object");
                    requireKeys(cp[i], {"rawTransaction", "profile"}, {}, where);
                    Candidate c;
                    c.profile = inspectionProfile(cp[i]["profile"]);
                    if (!cp[i]["rawTransaction"].isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction must be a hex string");
                    c.hex = cp[i]["rawTransaction"].asString();
                    if ((c.hex.size() > 2 * MAX_RAW_TX_BYTES) || !isLowerHex(c.hex)) {
                        throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction must be lowercase hex of at most " + u64s(MAX_RAW_TX_BYTES) + " bytes");
                    }
                    try {
                        c.tx = parseRawTransaction(c.hex, MAX_RAW_TX_BYTES);
                    } catch (const RawTxError& e) {
                        throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".rawTransaction: " + e.what());
                    }
                    if (!seenParents.insert(c.tx.txid).second) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + " repeats transaction " + c.tx.txid);
                    candidates.push_back(c);
                }
            }
            const Json::Value& outs = o["outputs"];
            if (!outs.isArray() || (outs.size() == 0) || (outs.size() > MAX_PLAN_OUTPUTS)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "outputs must hold 1-" + u64s(MAX_PLAN_OUTPUTS) + " outputs");
            }
            struct PlanOutput {
                std::string address;
                uint64_t atoms = 0;
                std::map<std::string, uint64_t> assets;
                std::vector<std::string> assetOrder;
            };
            std::vector<PlanOutput> plan;
            bool anyAssets = false;
            for (Json::ArrayIndex i = 0; i < outs.size(); i++) {
                std::string where = "outputs[" + std::to_string(i) + "]";
                requireKeys(outs[i], {"address", "dgbAtoms"}, {"assets"}, where);
                PlanOutput p;
                p.address = boundedToken(outs[i]["address"], where + ".address", MAX_ADDRESS_CHARS);
                p.atoms = decimalString(outs[i]["dgbAtoms"], where + ".dgbAtoms", checked::MAX_MONEY);
                if (p.atoms == 0) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".dgbAtoms must be positive");
                if (outs[i].isMember("assets")) {
                    const Json::Value& al = outs[i]["assets"];
                    if (!al.isArray() || (al.size() == 0) || (al.size() > MAX_ASSETS_PER_OUTPUT)) {
                        throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", where + ".assets must hold 1-" + u64s(MAX_ASSETS_PER_OUTPUT) + " entries");
                    }
                    for (Json::ArrayIndex k = 0; k < al.size(); k++) {
                        std::string w = where + ".assets[" + std::to_string(k) + "]";
                        requireKeys(al[k], {"assetId", "atoms"}, {}, w);
                        std::string id = boundedToken(al[k]["assetId"], w + ".assetId", 64);
                        uint64_t atoms = decimalString(al[k]["atoms"], w + ".atoms", UINT64_MAX);
                        if (atoms == 0) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", w + ".atoms must be positive");
                        if (p.assets.count(id)) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", w + " repeats an asset in the same output");
                        p.assets[id] = atoms;
                        p.assetOrder.push_back(id);
                        anyAssets = true;
                    }
                }
                plan.push_back(p);
            }

            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], s, a, c);
            Lineage L(s, a);

            std::vector<Diag> diags;
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a, readIdentity(s), c.genesis);
            r["decoderCommit"] = decoderCommit();
            r["profile"] = "DIGIASSET_TRANSFER";
            r["note"] = "unsigned plan only: no wallet selection, funding, locking, signing or broadcast was performed";
            if (!anyAssets) {
                diags.push_back({"PROFILE_MISMATCH", "preparetransfer builds DigiAsset transfers only; no output names an asset", -1});
                return finishStatus(r, diags);
            }
            //REV-05: plan totals checked before anything is built
            uint64_t planAtoms = 0;
            std::map<std::string, uint64_t> planAssets;
            for (size_t i = 0; i < plan.size(); i++) {
                if (!checked::addMoney(planAtoms, plan[i].atoms, planAtoms)) diags.push_back({"AMOUNT_OUT_OF_RANGE", "planned DGB exceeds MAX_MONEY", static_cast<int>(i)});
                for (const auto& kv: plan[i].assets) {
                    if (!checked::add(planAssets[kv.first], kv.second, planAssets[kv.first])) {
                        diags.push_back({"AMOUNT_OUT_OF_RANGE", "planned quantity of " + kv.first + " overflows", static_cast<int>(i)});
                    }
                }
            }
            if (!diags.empty()) return finishStatus(r, diags);

            //candidate parents: each spends confirmed outputs only (one level), must not already be
            //confirmed, and must spend witness programs only (its txid is then fixed before signing)
            std::vector<Inspection> parentInspections;
            std::map<std::string, size_t> parentIndex;
            Json::Value parentsJson(Json::arrayValue);
            for (size_t k = 0; k < candidates.size(); k++) {
                const Candidate& c = candidates[k];
                std::vector<Diag> pd;
                try {
                    Json::Value p = args();
                    p.append(c.tx.txid);
                    p.append(true);
                    Json::Value known = coreCall("getrawtransaction", p);
                    if (known.isMember("blockhash")) pd.push_back({"GRAPH_INVALID", "candidate parent " + c.tx.txid + " is already confirmed; spend its outputs as confirmed inputs", -1});
                } catch (const DigiByteException&) {
                }
                std::vector<Outpoint> pin;
                for (const RawTxIn& in: c.tx.vin) {
                    if (parentIndex.count(in.prevTxid)) pd.push_back({"GRAPH_INVALID", "candidate parents may spend confirmed outputs only", -1});
                    pin.push_back(Outpoint{in.prevTxid, in.prevVout});
                }
                Inspection pi;
                if (pd.empty()) {
                    pi = inspect(L, c.hex, pin, nullptr, c.profile);
                    for (size_t q = 0; q < pi.json["inputs"].size(); q++) {
                        if (!witnessProgram(pi.json["inputs"][static_cast<Json::ArrayIndex>(q)]["scriptPubKey"].asString())) {
                            pd.push_back({"GRAPH_UNSTABLE_PARENT", "candidate parent spends a non-witness output, so its txid changes when it is signed", -1});
                            break;
                        }
                    }
                } else {
                    pi.tx = c.tx;
                }
                pi.diags.insert(pi.diags.end(), pd.begin(), pd.end());
                Json::Value pj(Json::objectValue);
                pj["txid"] = c.tx.txid;
                pj["status"] = pi.diags.empty() ? "OK" : "REJECTED";
                pj["diagnostics"] = diagsJson(pi.diags);
                pj["outputsAre"] = "HYPOTHETICAL (never DA_ELIGIBLE, never in chain.db)";
                parentsJson.append(pj);
                parentIndex[c.tx.txid] = k;
                parentInspections.push_back(pi);
            }
            if (!candidates.empty()) r["candidateParents"] = parentsJson;

            std::vector<Resolved> resolved;
            Json::Value inputsJson(Json::arrayValue);
            std::map<std::string, DigiAsset> templates; //assetId -> an input's asset object
            for (size_t i = 0; i < inputs.size(); i++) {
                auto pit = parentIndex.find(inputs[i].txid);
                if (pit != parentIndex.end()) {
                    resolved.push_back(hypotheticalInput(parentInspections[pit->second], pit->second, inputs[i], static_cast<int>(i)));
                } else {
                    resolved.push_back(resolveOutpoint(L, inputs[i], static_cast<int>(i)));
                }
                inputsJson.append(resolved.back().json);
                diags.insert(diags.end(), resolved.back().diags.begin(), resolved.back().diags.end());
                for (const DigiAsset& asset: resolved.back().utxo.assets) templates.emplace(asset.getAssetId(), asset);
            }
            r["inputs"] = inputsJson;
            if (!diags.empty()) return finishStatus(r, diags);

            //plan outputs: addresses must be valid for this network; asset carriers are the
            //builder's fixed value, never silently changed
            for (size_t i = 0; i < plan.size(); i++) {
                Json::Value p = args();
                p.append(plan[i].address);
                if (!coreCall("validateaddress", p)["isvalid"].asBool()) {
                    diags.push_back({"UNSUPPORTED_SCRIPT", "address is not valid on this network", static_cast<int>(i)});
                }
                if (!plan[i].assets.empty() && (plan[i].atoms != DigiAssetConstants::DIGIBYTE_DUST)) {
                    diags.push_back({"AMOUNT_MISMATCH", "asset outputs carry exactly " + u64s(DigiAssetConstants::DIGIBYTE_DUST) + " atoms (the existing builder's carrier)", static_cast<int>(i)});
                }
                for (const auto& kv: plan[i].assets) {
                    if (templates.count(kv.first) == 0) diags.push_back({"ASSET_UNKNOWN", kv.first + " is not carried by any input", static_cast<int>(i)});
                }
            }
            if (!diags.empty()) return finishStatus(r, diags);

            //build with the existing builder
            DigiByteTransaction tx;
            std::string unsignedHex;
            std::string payload;
            try {
                for (const Resolved& in: resolved) tx.addInput(in.utxo);
                for (const PlanOutput& p: plan) {
                    if (p.assets.empty()) {
                        tx.addDigiByteOutput(p.address, p.atoms);
                    } else {
                        std::vector<DigiAsset> list;
                        for (const std::string& id: p.assetOrder) {
                            DigiAsset asset = templates.at(id);
                            asset.setCount(p.assets.at(id));
                            list.push_back(asset);
                        }
                        tx.addDigiAssetOutput(p.address, list);
                    }
                }
                payload = tx.encodeAssetOpReturn();
                unsignedHex = AssetWallet::buildUnsignedRawTransaction(core(), tx);
                if (timing.any) unsignedHex = applyTiming(unsignedHex, timing);
            } catch (const DigiByteException& e) {
                diags.push_back({"UNSUPPORTED_SCRIPT", "DigiByte Core refused to construct the transaction: " + e.getMessage(), -1});
                return finishStatus(r, diags);
            } catch (const std::exception& e) {
                diags.push_back({"AMOUNT_MISMATCH", std::string("the builder refused the plan: ") + e.what(), -1});
                return finishStatus(r, diags);
            }

            //independent inspection of the produced bytes, then comparison with the plan
            Inspection ins = inspect(L, unsignedHex, inputs, &resolved, "DIGIASSET_TRANSFER");
            diags.insert(diags.end(), ins.diags.begin(), ins.diags.end());
            if (diags.empty()) {
                if (ins.tx.vout.size() != plan.size() + 1) {
                    diags.push_back({"ORDER_MISMATCH", "the built transaction does not have the planned outputs plus one OP_RETURN", -1});
                } else {
                    for (size_t i = 0; i < plan.size(); i++) {
                        const Json::Value& oj = ins.json["outputs"][static_cast<Json::ArrayIndex>(i)];
                        if (oj["address"].asString() != plan[i].address) diags.push_back({"ORDER_MISMATCH", "output address differs from the plan", static_cast<int>(i)});
                        if (ins.tx.vout[i].atoms != plan[i].atoms) diags.push_back({"AMOUNT_MISMATCH", "output DGB differs from the plan", static_cast<int>(i)});
                        if (ins.outputAssets[i] != plan[i].assets) diags.push_back({"AMOUNT_MISMATCH", "decoded asset allocation differs from the plan", static_cast<int>(i)});
                    }
                    if (ins.json["opReturn"]["vout"].asUInt() != plan.size()) diags.push_back({"ORDER_MISMATCH", "the OP_RETURN is not the last output", -1});
                }
            }
            requireUnchanged(s, a, c);
            r["inspection"] = ins.json;
            if (diags.empty() && timing.any) {
                //the timing fields are verified on the produced bytes, not assumed
                if (timing.setLock && (ins.tx.locktime != timing.lockTime)) diags.push_back({"ORDER_MISMATCH", "nLockTime differs from the request", -1});
                for (size_t i = 0; i < timing.sequences.size(); i++) {
                    if (ins.tx.vin[i].sequence != timing.sequences[i]) diags.push_back({"ORDER_MISMATCH", "nSequence differs from the request", static_cast<int>(i)});
                }
                r["lockTime"] = u64s(ins.tx.locktime);
                Json::Value sq(Json::arrayValue);
                for (const RawTxIn& in: ins.tx.vin) sq.append(static_cast<Json::UInt>(in.sequence));
                r["sequences"] = sq;
            }
            if (diags.empty()) {
                r["unsignedTransaction"] = unsignedHex;
                r["txid"] = ins.tx.txid;
                r["assetPayload"] = payload;
                r["feeAtoms"] = ins.json["feeAtoms"];
            }
            return finishStatus(r, diags);
        }

        Json::Value getEvidence(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "txid", "blockHash"}, {}, "params[0]");
            std::string txid = hex64(o["txid"], "txid");
            std::string blockHash = hex64(o["blockHash"], "blockHash");
            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], s, a, c);
            Coverage cov = coverage(s, a);
            std::vector<Diag> diags;
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a, readIdentity(s), c.genesis);
            r["coverage"] = coverageJson(s, a);
            r["decoderCommit"] = decoderCommit();
            r["trust"] = "data for independent replay; not a proof of consensus-enforced DigiAsset validity";
            r["historyComplete"] = false;
            VerifiedHeader hdr;
            std::string code;
            std::string bad = verifiedBlock(s, a, cov, blockHash, hdr, code);
            r["block"]["hash"] = blockHash;
            r["block"]["height"] = u64s(hdr.height);
            if (!bad.empty()) {
                //REV-06: rows that are missing because history was pruned or never covered are
                //reported as incomplete history, never as complete (empty) evidence
                diags.push_back({code, bad, -1});
                requireUnchanged(s, a, c);
                return finishStatus(r, diags);
            }
            Json::Value raw;
            try {
                Json::Value p = args();
                p.append(txid);
                p.append(true);
                p.append(blockHash);
                raw = coreCall("getrawtransaction", p);
            } catch (const DigiByteException& e) {
                diags.push_back({"PREVOUT_UNKNOWN", "the transaction is not in that block: " + e.getMessage(), -1});
                requireUnchanged(s, a, c);
                return finishStatus(r, diags);
            }
            try {
                RawTx tx = parseRawTransaction(raw["hex"].asString(), 4000000);
                if (tx.txid != txid) diags.push_back({"PREVOUT_UNKNOWN", "transaction bytes hash to " + tx.txid, -1});
            } catch (const RawTxError& e) {
                diags.push_back({"PREVOUT_UNKNOWN", e.what(), -1});
            }
            r["rawTransaction"] = raw["hex"];
            auto rowJson = [&s](const Snapshot::UtxoRow& row) {
                Json::Value j(Json::objectValue);
                j["txid"] = row.txid;
                j["vout"] = row.vout;
                j["address"] = row.address;
                j["heightCreated"] = u64s(row.heightCreated);
                j["spent"] = row.destroyed;
                if (row.destroyed) {
                    j["heightSpent"] = u64s(row.heightDestroyed);
                    j["spentTxid"] = row.spentTxid;
                }
                if (!row.hasAout) {
                    j["dgbAtoms"] = u64s(row.amount);
                } else {
                    Snapshot::AssetRow ar;
                    j["aout"] = row.aout;
                    j["atoms"] = u64s(row.amount);
                    j["issuance"] = row.issuance;
                    if (s.asset(row.assetIndex, ar)) {
                        j["assetId"] = ar.assetId;
                        std::vector<std::string> iss = s.issuanceTxids(row.assetIndex);
                        Json::Value ia(Json::arrayValue);
                        for (const std::string& t: iss) ia.append(t);
                        j["issuanceTxids"] = ia;
                    } else {
                        j["assetId"] = Json::Value(Json::nullValue);
                    }
                }
                return j;
            };
            Json::Value created(Json::arrayValue);
            for (const Snapshot::UtxoRow& row: s.rowsCreatedBy(txid)) created.append(rowJson(row));
            Json::Value spent(Json::arrayValue);
            for (const Snapshot::UtxoRow& row: s.rowsSpentBy(txid)) spent.append(rowJson(row));
            r["indexedOutputs"] = created;
            r["indexedSpentInputs"] = spent;
            r["historyComplete"] = diags.empty();
            r["rowsNote"] = "outputs without DigiAssets have no rows unless the node stores non-asset outputs (storenonassetutxo)";
            requireUnchanged(s, a, c);
            return finishStatus(r, diags);
        }

        const std::map<std::string, std::function<Json::Value(const Json::Value&)>>& table() {
            static const std::map<std::string, std::function<Json::Value(const Json::Value&)>> t = {
                    {"dsasset_capabilities", capabilities},
                    {"dsasset_getindexanchor", getIndexAnchor},
                    {"dsasset_resolveprevouts", resolvePrevouts},
                    {"dsasset_preparetransfer", prepareTransfer},
                    {"dsasset_inspecttransaction", inspectTransaction},
                    {"dsasset_getevidence", getEvidence},
                    {"dsasset_inspectgraph", inspectGraph}};
            return t;
        }

    } // namespace

    void setLineageCheckpoints(bool enabled) {
        g_lineageCheckpoints.store(enabled);
    }

    bool isMethod(const std::string& method) {
        return table().count(method) != 0;
    }

    Json::Value dispatch(const std::string& method, const Json::Value& params) {
        auto it = table().find(method);
        if (it == table().end()) throw ApiError(ERR_METHOD_NOT_FOUND, "METHOD_NOT_FOUND", "unknown method");
        try {
            return it->second(params);
        } catch (const ApiError&) {
            throw;
        } catch (const SnapshotError& e) {
            throw ApiError(ERR_UNAVAILABLE, "INDEX_UNAVAILABLE", e.what());
        } catch (const DigiByteException& e) {
            throw ApiError(ERR_UNAVAILABLE, "NODE_UNAVAILABLE", "DigiByte Core call failed: " + e.getMessage());
        }
    }

} // namespace DSAsset
