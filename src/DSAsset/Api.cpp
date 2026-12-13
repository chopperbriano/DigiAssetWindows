// DSAsset/Api.cpp - see Api.h.
//
// Data sources, kept separate on purpose (DSIP-0001 §4):
//   - native facts (transactions, scripts, atom values, spent state, active chain) come from
//     DigiByte Core and from parsing the actual bytes (DSAsset/RawTx);
//   - DigiAsset facts come only from a read-only committed snapshot of chain.db
//     (DSAsset/Snapshot), checked against the committed anchor;
//   - candidate transactions are decoded by the existing decoder through its context-injected
//     entry point (DigiByteTransaction::decodeCandidate), never trusting the builder.
#include "DSAsset/Api.h"
#include "AppMain.h"
#include "AssetWallet.h"
#include "BitIO.h"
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
#include "serialize.h"
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <vector>

#ifndef DSASSET_DECODER_COMMIT
#define DSASSET_DECODER_COMMIT "unknown"
#endif

namespace DSAsset {

    std::string decoderCommit() {
        return DSASSET_DECODER_COMMIT;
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

        Json::Value coreCall(const std::string& method, const Json::Value& params) {
            return core()->sendcommand(method, params);
        }

        Json::Value args() { return Json::Value(Json::arrayValue); }

        //Core's DigiDollar marker: low 16 bits of the version are 0x0770
        //(DigiByte v9.26.7 src/consensus/digidollar.cpp)
        bool isDigiDollarVersion(int32_t version) {
            return (static_cast<uint32_t>(version) & 0xFFFFu) == 0x0770u;
        }

        bool supportedScriptType(const std::string& type) {
            return (type == "pubkeyhash") || (type == "scripthash") || (type == "witness_v0_keyhash") ||
                   (type == "witness_v0_scripthash") || (type == "witness_v1_taproot");
        }

        //exact atoms from a Core JSON amount, only used as a consistency check against the bytes
        bool jsonAmountEquals(const Json::Value& v, uint64_t atoms) {
            if (!v.isNumeric()) return false;
            double d = v.asDouble();
            if (d < 0) return false;
            return static_cast<uint64_t>(std::llround(d * 100000000.0)) == atoms;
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
                uint64_t digit = static_cast<uint64_t>(c - '0');
                if (out > (UINT64_MAX - digit) / 10) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", what + " is out of range");
                out = out * 10 + digit;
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
            std::map<std::string, std::string> ident = s.identity();
            if ((ident["genesis"] != c.genesis) || (ident["profile"] != profile.name)) {
                throw ApiError(ERR_REJECTED, "CHAIN_MISMATCH", "chain.db identity does not match the connected network");
            }
            return c;
        }

        bool coverageVerified(Snapshot& s, const Snapshot::Anchor& a, uint64_t height) {
            if (!a.committed || (height > a.height)) return false;
            if (height < activeAssetStartHeight()) return false;
            std::map<std::string, std::string> ident = s.identity();
            //the database must have been bound to this network before it indexed anything
            //(boundAtHeight 1 = only the seed row existed); otherwise rows written by another
            //binary or chain could be missing and absence would prove nothing
            return ident.count("boundAtHeight") && (ident["boundAtHeight"] == "1" || ident["boundAtHeight"] == "0");
        }

        Json::Value coverageJson(Snapshot& s, const Snapshot::Anchor& a) {
            Json::Value c(Json::objectValue);
            std::map<std::string, std::string> ident = s.identity();
            c["fromHeight"] = u64s(activeAssetStartHeight());
            c["toHeight"] = a.committed ? Json::Value(u64s(a.height)) : Json::Value(Json::nullValue);
            c["identityBoundAtHeight"] = ident.count("boundAtHeight") ? ident["boundAtHeight"] : "";
            c["verified"] = a.committed && coverageVerified(s, a, a.height);
            c["meaning"] = "every transaction in blocks fromHeight..toHeight has been asset processed and committed";
            return c;
        }

        Json::Value anchorJson(const Snapshot::Anchor& a) {
            Json::Value j(Json::objectValue);
            j["committed"] = a.committed;
            j["height"] = a.committed ? Json::Value(u64s(a.height)) : Json::Value(Json::nullValue);
            j["hash"] = a.committed ? Json::Value(a.hash) : Json::Value(Json::nullValue);
            j["generation"] = u64s(a.generation);
            j["rewinds"] = u64s(a.rewinds);
            return j;
        }

        //the index must be exactly at Core's active tip, and the caller must name that anchor
        void requireAnchor(const Json::Value& callerAnchor, const Snapshot::Anchor& a, const ChainState& c) {
            requireKeys(callerAnchor, {"height", "hash"}, {}, "anchor");
            uint64_t height = decimalString(callerAnchor["height"], "anchor.height", 0xFFFFFFFFull);
            std::string hash = hex64(callerAnchor["hash"], "anchor.hash");
            if (!a.committed) throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "the index has not committed any block yet");
            if (c.tipHeight > a.height) {
                throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "index committed " + u64s(a.height) + ", DigiByte Core tip is " + u64s(c.tipHeight));
            }
            if ((c.tipHeight < a.height) || (coreHashAt(a.height) != a.hash)) {
                throw ApiError(ERR_REJECTED, "INDEX_REORG", "the committed anchor " + a.hash + " is not on DigiByte Core's active chain");
            }
            if ((height != a.height) || (hash != a.hash)) {
                throw ApiError(ERR_REJECTED, (height == a.height) ? "INDEX_REORG" : "ANCHOR_STALE",
                               "caller anchor " + u64s(height) + "/" + hash + " is not the committed anchor " + u64s(a.height) + "/" + a.hash +
                                       " (generation " + u64s(a.generation) + ")");
            }
        }

        //after the work: the anchor and Core tip must not have moved, or nothing read is trusted
        void requireUnchanged(const Snapshot::Anchor& a, const ChainState& c) {
            Snapshot after(dbFile());
            Snapshot::Anchor a2 = after.anchor();
            ChainState c2 = chainState();
            if ((a2.generation != a.generation) || (a2.committed != a.committed) || (a2.height != a.height) || (a2.hash != a.hash)) {
                throw ApiError(ERR_REJECTED, (a2.generation != a.generation) ? "INDEX_REORG" : "ANCHOR_STALE",
                               "the committed anchor moved while the request was being answered; retry with the new anchor");
            }
            if (c2.tipHash != c.tipHash) {
                throw ApiError(ERR_REJECTED, "INDEX_BEHIND", "DigiByte Core's tip moved while the request was being answered; retry");
            }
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

        Resolved resolveOutpoint(Snapshot& s, const Snapshot::Anchor& a, const Outpoint& op, int index) {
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

            //script: supported type, exactly one address, and the address must encode this script
            const Json::Value& spk = raw["vout"][op.vout]["scriptPubKey"];
            std::string type = spk["type"].asString();
            std::vector<std::string> addresses;
            DigiByteCore::extractScriptPubKeyAddresses(spk, addresses);
            r.json["scriptType"] = type;
            if (spk["hex"].asString() != out.scriptPubKeyHex) fail("UNSUPPORTED_SCRIPT", "Core's decoded script differs from the bytes");
            if (!supportedScriptType(type) || (addresses.size() != 1)) {
                fail("UNSUPPORTED_SCRIPT", "script type " + type + " is outside the supported profile");
            } else if (!validateAddressScript(addresses[0], out.scriptPubKeyHex)) {
                fail("UNSUPPORTED_SCRIPT", "address " + addresses[0] + " does not encode the output script");
            } else {
                r.utxo.address = addresses[0];
                r.json["address"] = addresses[0];
            }

            //confirmed, on the active chain, at or below the committed anchor, same block in the index
            if (!raw.isMember("blockhash")) {
                fail("PREVOUT_UNCONFIRMED", "the creating transaction is not confirmed");
                return finish();
            }
            std::string blockHash = raw["blockhash"].asString();
            Json::Value p = args();
            p.append(blockHash);
            Json::Value header = coreCall("getblockheader", p);
            uint64_t height = header["height"].asUInt64();
            r.json["sourceBlock"]["height"] = u64s(height);
            r.json["sourceBlock"]["hash"] = blockHash;
            if (header["confirmations"].asInt() < 1) fail("INDEX_REORG", "the creating block is not on the active chain");
            if (!a.committed || (height > a.height)) fail("INDEX_BEHIND", "the creating block is above the committed anchor");
            std::string indexedHash;
            if (!s.blockHash(height, indexedHash) || (indexedHash != blockHash)) {
                fail("INDEX_REORG", "the index holds a different block at height " + u64s(height));
            }

            //unspent, counting the mempool
            Json::Value tp = args();
            tp.append(op.txid);
            tp.append(op.vout);
            tp.append(true);
            Json::Value txout = coreCall("gettxout", tp);
            if (txout.isNull()) {
                fail("PREVOUT_SPENT", "spent on the active chain or by a mempool transaction");
            } else {
                if (txout["scriptPubKey"]["hex"].asString() != out.scriptPubKeyHex) fail("UNSUPPORTED_SCRIPT", "gettxout script differs from the bytes");
                if (!jsonAmountEquals(txout["value"], out.atoms)) fail("AMOUNT_MISMATCH", "gettxout value differs from the bytes");
            }

            //DigiAsset facts from the committed snapshot
            std::vector<Snapshot::UtxoRow> rows = s.outpointRows(op.txid, op.vout);
            Json::Value assets(Json::arrayValue);
            for (const Snapshot::UtxoRow& row: rows) {
                if (row.destroyed) {
                    fail("INDEX_REORG", "the index marks this output spent at height " + u64s(row.heightDestroyed) + " but Core reports it unspent");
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
                DigiAssetRules rules;
                if (!ar.rules.empty()) {
                    size_t i = 0;
                    deserialize(ar.rules, i, rules);
                }
                if (!rules.empty() || ar.hasExpires) fail("UNSUPPORTED_RULE", ar.assetId + " has rules; only rule-free assets are supported");
                DigiAsset asset(ar.assetIndex, ar.assetId, ar.cid, KYC(ar.issueAddress), rules,
                                static_cast<unsigned int>(ar.heightCreated), static_cast<unsigned int>(ar.heightUpdated), row.amount);
                aj["divisibility"] = asset.getDecimals();
                aj["locked"] = asset.isLocked();
                aj["aggregation"] = asset.isAggregable() ? "aggregable" : (asset.isHybrid() ? "hybrid" : "dispersed");
                aj["rules"] = rules.empty() ? "none" : "present";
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
            r.json["assets"] = assets;
            if (r.carriesAssets) {
                r.json["classification"] = "DA_ELIGIBLE";
            } else if (rows.empty() && !coverageVerified(s, a, height)) {
                fail("ASSET_UNKNOWN", "no asset record and index coverage of height " + u64s(height) + " is not proven");
            } else {
                r.json["classification"] = "DGB_ONLY";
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
        };

        //builds the decoder's input from the actual bytes plus Core's script decoding, with
        //addresses read in both JSON shapes (Core v9.26.7 emits singular "address")
        getrawtransaction_t candidateData(const RawTx& tx, const Json::Value& decoded, std::vector<Diag>& diags) {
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
            for (size_t i = 0; i < tx.vout.size(); i++) {
                const Json::Value& jv = decoded["vout"][static_cast<Json::ArrayIndex>(i)];
                vout_t out;
                out.n = static_cast<unsigned int>(i);
                out.valueS = tx.vout[i].atoms; //exact, from the bytes
                out.value = static_cast<double>(tx.vout[i].atoms) / 100000000.0;
                out.scriptPubKey.hex = tx.vout[i].scriptPubKeyHex;
                out.scriptPubKey.type = jv["scriptPubKey"]["type"].asString();
                out.scriptPubKey.assm = jv["scriptPubKey"]["asm"].asString();
                DigiByteCore::extractScriptPubKeyAddresses(jv["scriptPubKey"], out.scriptPubKey.addresses);
                if (jv["scriptPubKey"]["hex"].asString() != tx.vout[i].scriptPubKeyHex) {
                    diags.push_back({"UNSUPPORTED_SCRIPT", "Core's decoded script differs from the bytes", static_cast<int>(i)});
                }
                if (!jsonAmountEquals(jv["value"], tx.vout[i].atoms)) {
                    diags.push_back({"AMOUNT_MISMATCH", "Core's decoded value differs from the bytes", static_cast<int>(i)});
                }
                d.vout.push_back(out);
            }
            return d;
        }

        Inspection inspect(Snapshot& s, const Snapshot::Anchor& a, const std::string& hex,
                           const std::vector<Outpoint>& expected, std::vector<Resolved>* preResolved) {
            Inspection ins;
            auto fail = [&ins](const std::string& code, const std::string& msg, int index = -1) { ins.diags.push_back({code, msg, index}); };
            try {
                ins.tx = parseRawTransaction(hex, MAX_RAW_TX_BYTES);
            } catch (const RawTxError& e) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", std::string("rawTransaction: ") + e.what());
            }
            const RawTx& tx = ins.tx;
            ins.json["txid"] = tx.txid;
            ins.json["version"] = tx.version;
            ins.json["locktime"] = u64s(tx.locktime);
            ins.json["hasWitness"] = tx.hasWitness;
            ins.json["decoderCommit"] = decoderCommit();
            ins.json["anchor"] = anchorJson(a);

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
                    for (size_t i = 0; i < expected.size(); i++) resolved.push_back(resolveOutpoint(s, a, expected[i], static_cast<int>(i)));
                }
                for (const Resolved& r: resolved) {
                    inputsJson.append(r.json);
                    for (const Diag& d: r.diags) ins.diags.push_back(d);
                    inAtoms += r.atoms;
                    for (const DigiAsset& asset: r.utxo.assets) inAssets[asset.getAssetId()] += asset.getCount();
                }
            }
            ins.json["inputs"] = inputsJson;
            if (!ins.diags.empty()) return ins;

            //outputs: exact values and scripts from the bytes, cross-checked with Core
            Json::Value decoded;
            try {
                Json::Value p = args();
                p.append(hex);
                decoded = coreCall("decoderawtransaction", p);
            } catch (const DigiByteException& e) {
                fail("DECODE_FALLBACK", "DigiByte Core cannot decode the transaction: " + e.getMessage());
                return ins;
            }
            if (decoded["txid"].asString() != tx.txid) fail("DECODE_FALLBACK", "Core's txid differs from the bytes");
            getrawtransaction_t data = candidateData(tx, decoded, ins.diags);

            uint64_t outAtoms = 0;
            std::vector<int> nulldata;
            for (size_t i = 0; i < data.vout.size(); i++) {
                const vout_t& o = data.vout[i];
                outAtoms += o.valueS;
                if (o.scriptPubKey.type == "nulldata") {
                    nulldata.push_back(static_cast<int>(i));
                    if (o.valueS != 0) fail("AMOUNT_MISMATCH", "OP_RETURN output carries DGB", static_cast<int>(i));
                    continue;
                }
                if (!supportedScriptType(o.scriptPubKey.type) || (o.scriptPubKey.addresses.size() != 1)) {
                    fail("UNSUPPORTED_SCRIPT", "output script type " + o.scriptPubKey.type + " is outside the supported profile", static_cast<int>(i));
                } else if (!validateAddressScript(o.scriptPubKey.addresses[0], o.scriptPubKey.hex)) {
                    fail("UNSUPPORTED_SCRIPT", "address does not encode the output script", static_cast<int>(i));
                }
            }
            if (outAtoms > inAtoms) fail("AMOUNT_MISMATCH", "outputs spend " + u64s(outAtoms) + " atoms but inputs hold " + u64s(inAtoms));
            ins.json["feeAtoms"] = (outAtoms <= inAtoms) ? Json::Value(u64s(inAtoms - outAtoms)) : Json::Value(Json::nullValue);

            //payload classification before the decoder runs (issuance never reaches the decoder:
            //the historical issuance path reads the live database)
            bool assetInputs = !inAssets.empty();
            std::string type = "STANDARD";
            if (nulldata.size() > 1) {
                fail("DECODE_FALLBACK", "more than one OP_RETURN output; the historical decoder reads only the first");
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
                } else if (!assetInputs) {
                    fail("DECODE_FALLBACK", "transfer payload without asset inputs is ignored by the historical decoder");
                } else {
                    type = "DIGIASSET_TRANSFER";
                }
            }

            //decode with the existing decoder through the candidate entry point
            ins.outputAssets.assign(data.vout.size(), {});
            if (ins.diags.empty()) {
                std::vector<AssetUTXO> inputUtxos;
                for (const Resolved& r: resolved) inputUtxos.push_back(r.utxo);
                uint64_t time = 0;
                try {
                    Json::Value p = args();
                    p.append(a.hash);
                    time = coreCall("getblockheader", p)["time"].asUInt64();
                } catch (...) {}
                ins.json["context"]["height"] = u64s(a.height + 1);
                ins.json["context"]["time"] = u64s(time);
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
                    for (unsigned int i = 0; i < decodedTx.getOutputCount(); i++) {
                        AssetUTXO o = decodedTx.getOutput(i);
                        for (const DigiAsset& asset: o.assets) {
                            ins.outputAssets[i][asset.getAssetId()] += asset.getCount();
                            outAssets[asset.getAssetId()] += asset.getCount();
                        }
                    }
                    if (outAssets != inAssets) fail("BURN_DETECTED", "asset quantities on the outputs differ from the inputs");
                } catch (const std::exception& e) {
                    fail("DECODE_FALLBACK", std::string("decoder refused the transaction: ") + e.what());
                }
            }

            Json::Value outputsJson(Json::arrayValue);
            for (size_t i = 0; i < data.vout.size(); i++) {
                Json::Value oj(Json::objectValue);
                oj["n"] = static_cast<Json::UInt>(i);
                oj["scriptPubKey"] = data.vout[i].scriptPubKey.hex;
                oj["scriptType"] = data.vout[i].scriptPubKey.type;
                oj["address"] = data.vout[i].scriptPubKey.addresses.empty() ? Json::Value(Json::nullValue) : Json::Value(data.vout[i].scriptPubKey.addresses[0]);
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
            j["anchor"] = anchorJson(a);
            j["coreTip"]["height"] = u64s(c.tipHeight);
            j["coreTip"]["hash"] = c.tipHash;
            j["indexHeaderHeight"] = u64s(s.headerHeight());
            j["indexHeaderNote"] = "the newest header row can name a block still being processed; only anchor is committed";
            std::string status;
            if (!a.committed) {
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
                    (a2.committed == a.committed) && (c2.tipHash == c.tipHash)) {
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
            r["supportedAssetProfile"] = ASSET_PROFILE;
            Json::Value f(Json::objectValue);
            f["resolvePrevouts"] = true;
            f["prepareTransfer"] = true;
            f["inspectTransaction"] = true;
            f["evidence"] = true;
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
            f["productionNetworks"] = false;
            r["features"] = f;
            Json::Value l(Json::objectValue);
            l["maxBodyBytes"] = u64s(MAX_BODY_BYTES);
            l["maxOutpoints"] = u64s(MAX_OUTPOINTS);
            l["maxPlanOutputs"] = u64s(MAX_PLAN_OUTPUTS);
            l["maxAssetsPerOutput"] = u64s(MAX_ASSETS_PER_OUTPUT);
            l["maxRawTransactionBytes"] = u64s(MAX_RAW_TX_BYTES);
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
            requireAnchor(o["anchor"], a, c);
            std::vector<Diag> diags;
            Json::Value outs(Json::arrayValue);
            for (size_t i = 0; i < outpoints.size(); i++) {
                Resolved r = resolveOutpoint(s, a, outpoints[i], static_cast<int>(i));
                outs.append(r.json);
                diags.insert(diags.end(), r.diags.begin(), r.diags.end());
            }
            requireUnchanged(a, c);
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a);
            r["outputs"] = outs;
            r["decoderCommit"] = decoderCommit();
            return finishStatus(r, diags);
        }

        Json::Value inspectTransaction(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "rawTransaction", "expectedInputs"}, {}, "params[0]");
            std::vector<Outpoint> expected = outpointList(o["expectedInputs"], "expectedInputs");
            if (!o["rawTransaction"].isString()) throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "rawTransaction must be a hex string");
            std::string hex = o["rawTransaction"].asString();
            if ((hex.size() > 2 * MAX_RAW_TX_BYTES) || !isLowerHex(hex)) {
                throw ApiError(ERR_INVALID_PARAMS, "INVALID_REQUEST", "rawTransaction must be lowercase hex of at most " + u64s(MAX_RAW_TX_BYTES) + " bytes");
            }
            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], a, c);
            Inspection ins = inspect(s, a, hex, expected, nullptr);
            requireUnchanged(a, c);
            ins.json["networkGenesis"] = c.genesis;
            return finishStatus(ins.json, ins.diags);
        }

        Json::Value prepareTransfer(const Json::Value& params) {
            const Json::Value& o = singleObject(params);
            requireKeys(o, {"apiVersion", "networkGenesis", "anchor", "inputs", "outputs"}, {}, "params[0]");
            std::vector<Outpoint> inputs = outpointList(o["inputs"], "inputs");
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
            for (Json::ArrayIndex i = 0; i < outs.size(); i++) {
                std::string where = "outputs[" + std::to_string(i) + "]";
                requireKeys(outs[i], {"address", "dgbAtoms"}, {"assets"}, where);
                PlanOutput p;
                p.address = boundedToken(outs[i]["address"], where + ".address", MAX_ADDRESS_CHARS);
                p.atoms = decimalString(outs[i]["dgbAtoms"], where + ".dgbAtoms", 2100000000000000000ull);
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
                    }
                }
                plan.push_back(p);
            }

            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            requireAnchor(o["anchor"], a, c);

            std::vector<Diag> diags;
            std::vector<Resolved> resolved;
            Json::Value inputsJson(Json::arrayValue);
            std::map<std::string, DigiAsset> templates; //assetId -> an input's asset object
            for (size_t i = 0; i < inputs.size(); i++) {
                resolved.push_back(resolveOutpoint(s, a, inputs[i], static_cast<int>(i)));
                inputsJson.append(resolved.back().json);
                diags.insert(diags.end(), resolved.back().diags.begin(), resolved.back().diags.end());
                for (const DigiAsset& asset: resolved.back().utxo.assets) templates.emplace(asset.getAssetId(), asset);
            }
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a);
            r["inputs"] = inputsJson;
            r["decoderCommit"] = decoderCommit();
            r["note"] = "unsigned plan only: no wallet selection, funding, locking, signing or broadcast was performed";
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
            } catch (const DigiByteException& e) {
                diags.push_back({"UNSUPPORTED_SCRIPT", "DigiByte Core refused to construct the transaction: " + e.getMessage(), -1});
                return finishStatus(r, diags);
            } catch (const std::exception& e) {
                diags.push_back({"AMOUNT_MISMATCH", std::string("the builder refused the plan: ") + e.what(), -1});
                return finishStatus(r, diags);
            }

            //independent inspection of the produced bytes, then comparison with the plan
            Inspection ins = inspect(s, a, unsignedHex, inputs, &resolved);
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
            requireUnchanged(a, c);
            r["inspection"] = ins.json;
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
            requireKeys(o, {"apiVersion", "networkGenesis", "txid", "blockHash"}, {}, "params[0]");
            std::string txid = hex64(o["txid"], "txid");
            std::string blockHash = hex64(o["blockHash"], "blockHash");
            Snapshot s(dbFile());
            ChainState c = checkNetwork(o, s);
            Snapshot::Anchor a = s.anchor();
            std::vector<Diag> diags;
            Json::Value r(Json::objectValue);
            r["networkGenesis"] = c.genesis;
            r["anchor"] = anchorJson(a);
            r["decoderCommit"] = decoderCommit();
            r["trust"] = "data for independent replay; not a proof of consensus-enforced DigiAsset validity";
            Json::Value header;
            try {
                Json::Value p = args();
                p.append(blockHash);
                header = coreCall("getblockheader", p);
            } catch (const DigiByteException& e) {
                diags.push_back({"INDEX_REORG", "DigiByte Core does not know block " + blockHash, -1});
                return finishStatus(r, diags);
            }
            uint64_t height = header["height"].asUInt64();
            r["block"]["hash"] = blockHash;
            r["block"]["height"] = u64s(height);
            if (header["confirmations"].asInt() < 1) diags.push_back({"INDEX_REORG", "the block is not on the active chain", -1});
            if (!a.committed || (height > a.height)) diags.push_back({"INDEX_BEHIND", "the block is above the committed anchor", -1});
            std::string indexed;
            if (!s.blockHash(height, indexed) || (indexed != blockHash)) diags.push_back({"INDEX_REORG", "the index holds a different block at this height", -1});
            Json::Value raw;
            try {
                Json::Value p = args();
                p.append(txid);
                p.append(true);
                p.append(blockHash);
                raw = coreCall("getrawtransaction", p);
            } catch (const DigiByteException& e) {
                diags.push_back({"PREVOUT_UNKNOWN", "the transaction is not in that block: " + e.getMessage(), -1});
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
            return finishStatus(r, diags);
        }

        const std::map<std::string, std::function<Json::Value(const Json::Value&)>>& table() {
            static const std::map<std::string, std::function<Json::Value(const Json::Value&)>> t = {
                    {"dsasset_capabilities", capabilities},
                    {"dsasset_getindexanchor", getIndexAnchor},
                    {"dsasset_resolveprevouts", resolvePrevouts},
                    {"dsasset_preparetransfer", prepareTransfer},
                    {"dsasset_inspecttransaction", inspectTransaction},
                    {"dsasset_getevidence", getEvidence}};
            return t;
        }

    } // namespace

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
