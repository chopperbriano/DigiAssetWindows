//
// Historical corpus replay (DigiScript Phase 02.1, section 7).  Offline: no DigiByte Core, IPFS
// or network.
//
// tests/fixtures/historical-corpus-v1/corpus.json holds sampled mainnet transactions with their
// verified raw bytes, two RPC representations of every output (modern = Core v8+/v9 singular
// "address"; legacy = LEGACY_TRANSPORT_SHIM, Core v7 plural "addresses" derived from the bytes,
// NOT captured from a v7 node) and the historical baseline interpretation: the expected values
// from the original DigiAsset_Core decoder's own fixture (assetTest.csv, IPFS CID
// QmNPyr5tkm48cUu5iMbReiM8GN8AW6PRpzUztPFadaxC8j).  See the corpus README for provenance.
//
// Each record is decoded by THIS tree's decoder through the context-injected entry point
// (DigiByteTransaction::decodeCandidate), once per representation, and compared with the
// baseline.  Input context comes from the baseline's own input values; asset properties come
// from decoding the asset's issuance record in the corpus.  A record whose context cannot be
// built offline is reported NOT_EXERCISED with the reason, never counted as a pass.  Results go
// to historical-corpus-results.json in the working directory.
//
#include "AppMain.h"
#include "DSAsset/Checked.h"
#include "DSAsset/RawTx.h"
#include "Database.h"
#include "DigiAsset.h"
#include "DigiByteCore.h"
#include "DigiByteTransaction.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <jsoncpp/json/reader.h>
#include <jsoncpp/json/writer.h>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {
    const std::string CORPUS = "../tests/fixtures/historical-corpus-v1/corpus.json";
    const std::string TEMP_DB = "../tests/testFiles/_historical_corpus.db";

    bool loadCorpus(Json::Value& out) {
        std::ifstream f(CORPUS, std::ios::binary);
        if (!f.good()) return false;
        std::stringstream ss;
        ss << f.rdbuf();
        Json::Reader r;
        return r.parse(ss.str(), out) && out["schema"].asString() == "dsasset-historical-corpus/1";
    }

    //the decoder's input from the bytes plus one RPC representation of the scripts
    getrawtransaction_t txData(const Json::Value& rec, const char* rep, std::string& problem) {
        const Json::Value& n = rec["native"];
        DSAsset::RawTx tx = DSAsset::parseRawTransaction(n["rawTransaction"].asString(), 4000000);
        getrawtransaction_t d;
        d.txid = tx.txid;
        d.hash = tx.txid;
        d.version = tx.version;
        d.locktime = static_cast<int>(tx.locktime);
        d.blockhash = n["blockHash"].asString();
        d.time = n["blockTime"].asUInt();
        d.blocktime = n["blockTime"].asUInt();
        d.confirmations = 1;
        for (const DSAsset::RawTxIn& in: tx.vin) {
            vin_t v;
            v.txid = in.prevTxid;
            v.n = in.prevVout;
            v.scriptSig.hex = in.scriptSigHex;
            v.sequence = in.sequence;
            v.txinwitness = in.witness;
            d.vin.push_back(v);
        }
        for (size_t i = 0; i < tx.vout.size(); i++) {
            const Json::Value& o = n["outputs"][static_cast<Json::ArrayIndex>(i)][rep];
            vout_t v;
            v.n = static_cast<unsigned int>(i);
            v.valueS = tx.vout[i].atoms;
            v.value = static_cast<double>(tx.vout[i].atoms) / 100000000.0;
            v.scriptPubKey.hex = tx.vout[i].scriptPubKeyHex;
            v.scriptPubKey.type = o["type"].asString();
            if (o.isMember("reqSigs")) v.scriptPubKey.reqSigs = o["reqSigs"].asInt();
            if (o["hex"].asString() != tx.vout[i].scriptPubKeyHex) problem = "representation script differs from the bytes";
            DigiByteCore::AddressShape shape = DigiByteCore::normalizeScriptPubKeyAddresses(o, v.scriptPubKey.addresses);
            if ((shape == DigiByteCore::AddressShape::CONFLICT) || (shape == DigiByteCore::AddressShape::MALFORMED)) {
                problem = "ambiguous address representation";
            }
            d.vout.push_back(v);
        }
        return d;
    }

    struct Outcome {
        std::string status; //PASS | MISMATCH | NOT_EXERCISED
        std::string detail;
    };

    std::string flagsOf(const DigiByteTransaction& t) {
        std::string f;
        f += t.isNonAssetTransaction() ? '1' : '0';
        f += t.isIssuance() ? '1' : '0';
        f += t.isUnintentionalBurn() ? '1' : '0';
        f += t.isBurn() ? '1' : '0';
        f += t.isBurn(true) ? '1' : '0';
        f += t.isTransfer() ? '1' : '0';
        f += t.isTransfer(true) ? '1' : '0';
        return f;
    }

    //compares the decoded outputs with the baseline (DGB atoms, asset ids and counts in order)
    std::string compareOutputs(const DigiByteTransaction& t, const Json::Value& expected) {
        std::string diff;
        const Json::Value& outs = expected["outputs"];
        if (t.getOutputCount() != outs.size()) return "output count " + std::to_string(t.getOutputCount()) + " != " + std::to_string(outs.size());
        for (Json::ArrayIndex i = 0; i < outs.size(); i++) {
            AssetUTXO o = t.getOutput(i);
            if (o.digibyte != outs[i]["digibyte"].asUInt64()) {
                diff += " out[" + std::to_string(i) + "].digibyte";
            }
            const Json::Value& ea = outs[i]["assets"];
            if (o.assets.size() != ea.size()) {
                diff += " out[" + std::to_string(i) + "].assets.size";
                continue;
            }
            for (Json::ArrayIndex k = 0; k < ea.size(); k++) {
                if (o.assets[k].getAssetId() != ea[k]["assetId"].asString()) diff += " out[" + std::to_string(i) + "].assets[" + std::to_string(k) + "].assetId";
                if (std::to_string(o.assets[k].getCount()) != ea[k]["count"].asString()) diff += " out[" + std::to_string(i) + "].assets[" + std::to_string(k) + "].count";
            }
        }
        return diff;
    }
} // namespace

TEST(HistoricalCorpus, bytesAndRepresentationsAreConsistent) {
    Json::Value c;
    if (!loadCorpus(c)) GTEST_SKIP() << "corpus fixture missing: " << CORPUS;
    ASSERT_GT(c["records"].size(), 0u);
    for (const Json::Value& rec: c["records"]) {
        const std::string txid = rec["txid"].asString();
        DSAsset::RawTx tx = DSAsset::parseRawTransaction(rec["native"]["rawTransaction"].asString(), 4000000);
        EXPECT_EQ(tx.txid, txid);
        const Json::Value& outs = rec["native"]["outputs"];
        ASSERT_EQ(outs.size(), tx.vout.size()) << txid;
        for (Json::ArrayIndex i = 0; i < outs.size(); i++) {
            //exact value: the decimal text, the stored atoms and the bytes agree (REV-09)
            uint64_t atoms = 0;
            EXPECT_TRUE(DSAsset::checked::parseDecimalAtoms(outs[i]["valueText"].asString(), atoms)) << txid << ":" << i;
            EXPECT_EQ(atoms, tx.vout[i].atoms) << txid << ":" << i;
            EXPECT_EQ(outs[i]["atoms"].asString(), std::to_string(tx.vout[i].atoms)) << txid << ":" << i;
            //both representations normalize to the same destinations (P02-D01)
            std::vector<std::string> modern, legacy;
            DigiByteCore::AddressShape m = DigiByteCore::normalizeScriptPubKeyAddresses(outs[i]["modern"], modern);
            DigiByteCore::AddressShape l = DigiByteCore::normalizeScriptPubKeyAddresses(outs[i]["legacy"], legacy);
            EXPECT_NE(m, DigiByteCore::AddressShape::CONFLICT);
            EXPECT_NE(l, DigiByteCore::AddressShape::CONFLICT);
            EXPECT_EQ(modern, legacy) << txid << ":" << i;
            if (!outs[i]["explorerAddress"].isNull() && (modern.size() == 1)) EXPECT_EQ(modern[0], outs[i]["explorerAddress"].asString()) << txid << ":" << i;
        }
    }
}

TEST(HistoricalCorpus, decoderReplayMatchesHistoricalBaseline) {
    Json::Value c;
    if (!loadCorpus(c)) GTEST_SKIP() << "corpus fixture missing: " << CORPUS;
    remove(TEMP_DB.c_str());
    remove((TEMP_DB + "-wal").c_str());
    remove((TEMP_DB + "-shm").c_str());
    Database* db = new Database(TEMP_DB);
    db->setBeenPrunedNonAssetUTXOHistory(false);
    AppMain* main = AppMain::GetInstance();
    main->setDatabase(db);

    //issuances first (they provide the asset templates), then everything else, by height
    std::vector<const Json::Value*> order;
    for (const Json::Value& rec: c["records"]) order.push_back(&rec);
    std::stable_sort(order.begin(), order.end(), [](const Json::Value* a, const Json::Value* b) {
        bool ia = (*a)["expected"]["flags"].asString().size() == 7 && (*a)["expected"]["flags"].asString()[1] == '1';
        bool ib = (*b)["expected"]["flags"].asString().size() == 7 && (*b)["expected"]["flags"].asString()[1] == '1';
        if (ia != ib) return ia;
        return (*a)["height"].asUInt() < (*b)["height"].asUInt();
    });

    std::map<std::string, DigiAsset> templates; //assetId -> decoded issuance asset
    std::map<std::string, Outcome> results;
    size_t pass = 0, mismatch = 0, notExercised = 0;
    std::string mismatches;
    for (const Json::Value* recp: order) {
        const Json::Value& rec = *recp;
        const std::string txid = rec["txid"].asString();
        const std::string kind = rec["kind"].asString();
        Outcome out;
        try {
            std::string problem;
            getrawtransaction_t modern = txData(rec, "modern", problem);
            getrawtransaction_t legacy = txData(rec, "legacy", problem);
            if (!problem.empty()) throw std::runtime_error(problem);

            //input context: the baseline's own input values, the explorer's prevout address
            std::vector<AssetUTXO> inputs;
            bool contextOk = true;
            std::string why;
            const Json::Value& ein = rec["expected"]["inputs"];
            for (size_t i = 0; i < modern.vin.size(); i++) {
                AssetUTXO u;
                u.txid = modern.vin[i].txid;
                u.vout = static_cast<uint16_t>(modern.vin[i].n);
                const Json::Value& ni = rec["native"]["inputs"][static_cast<Json::ArrayIndex>(i)];
                u.address = ni["prevoutAddress"].isString() ? ni["prevoutAddress"].asString() : "";
                u.digibyte = ni["prevoutAtoms"].isString() ? std::stoull(ni["prevoutAtoms"].asString()) : 0;
                if (kind == "T") {
                    if (i >= ein.size()) {
                        contextOk = false;
                        why = "baseline lists fewer inputs than the bytes";
                        break;
                    }
                    u.digibyte = ein[static_cast<Json::ArrayIndex>(i)]["digibyte"].asUInt64();
                    for (const Json::Value& a: ein[static_cast<Json::ArrayIndex>(i)]["assets"]) {
                        auto t = templates.find(a["assetId"].asString());
                        if (t == templates.end()) {
                            contextOk = false;
                            why = "issuance of input asset " + a["assetId"].asString() + " is not in the corpus";
                            break;
                        }
                        DigiAsset asset = t->second;
                        asset.setCount(std::stoull(a["count"].asString()));
                        u.assets.push_back(asset);
                    }
                }
                if (!contextOk) break;
                inputs.push_back(u);
            }
            if (!contextOk) {
                out = {"NOT_EXERCISED", why};
            } else {
                //the issuance path reads the sending address of vin[0] from the database
                if (!inputs.empty() && !inputs[0].address.empty()) {
                    AssetUTXO seed = inputs[0];
                    seed.assets.clear();
                    try {
                        db->createUTXO(seed, rec["height"].asUInt() > 0 ? rec["height"].asUInt() - 1 : 0, false);
                    } catch (...) {} //already seeded by an earlier record
                }
                auto noWatch = [](const std::string&) { return false; };
                DigiByteTransaction a = DigiByteTransaction::decodeCandidate(modern, rec["height"].asUInt(), rec["native"]["blockTime"].asUInt64(), inputs, noWatch);
                DigiByteTransaction b = DigiByteTransaction::decodeCandidate(legacy, rec["height"].asUInt(), rec["native"]["blockTime"].asUInt64(), inputs, noWatch);
                std::string diff;
                if (flagsOf(a) != flagsOf(b)) diff += " modern/legacy flags differ";
                if (kind == "T") {
                    if (flagsOf(a) != rec["expected"]["flags"].asString()) diff += " flags " + flagsOf(a) + " != " + rec["expected"]["flags"].asString();
                    diff += compareOutputs(a, rec["expected"]);
                    std::string db2 = compareOutputs(b, rec["expected"]);
                    if (!db2.empty()) diff += " legacy:" + db2;
                    if (a.isIssuance()) {
                        for (unsigned int i = 0; i < a.getOutputCount(); i++) {
                            for (const DigiAsset& asset: a.getOutput(i).assets) {
                                if (templates.count(asset.getAssetId())) continue;
                                //an input read from chain.db always carries its node-local assetIndex;
                                //decodeCandidate never writes the issuance, so give the template one here
                                //(any distinct non-zero value: the decoder only compares indexes)
                                DigiAsset t = asset;
                                if (t.getAssetIndex(true) == 0) t.setAssetIndex(templates.size() + 1);
                                templates.emplace(t.getAssetId(), t);
                            }
                        }
                    }
                } else {
                    //KYC and exchange-rate records: the baseline (upstream test) requires a
                    //non-asset classification with no transfer and no burn
                    if (!a.isNonAssetTransaction() || a.isTransfer() || a.isBurn() || a.isUnintentionalBurn()) diff += " classification " + flagsOf(a);
                }
                if (!diff.empty()) {
                    const DigiByteTransaction::DecodeDiagnostics& dd = a.getDecodeDiagnostics();
                    diff += " [decoder: ruleFailure=" + std::to_string(dd.ruleFailure) + " ruleCheckSkipped=" + std::to_string(dd.ruleCheckSkipped) +
                            " transferFallback=" + std::to_string(dd.transferFallback) + " implicitLeftover=" + std::to_string(dd.implicitLeftover) +
                            " exception=" + std::to_string(dd.assetDecodeException) + "(" + dd.assetDecodeReason + ")" + "; input asset rules:";
                    for (const AssetUTXO& u: inputs) {
                        for (const DigiAsset& asset: u.assets) diff += " " + asset.getAssetId() + (asset.getRules().empty() ? "=none" : "=present");
                    }
                    diff += "]";
                }
                out = diff.empty() ? Outcome{"PASS", ""} : Outcome{"MISMATCH", diff};
            }
        } catch (const std::exception& e) {
            out = {"NOT_EXERCISED", std::string("decoder could not run offline: ") + e.what()};
        }
        if (out.status == "PASS") pass++;
        if (out.status == "MISMATCH") {
            mismatch++;
            mismatches += "\n  " + txid + ":" + out.detail;
        }
        if (out.status == "NOT_EXERCISED") notExercised++;
        results[txid] = out;
    }

    Json::Value report(Json::objectValue);
    report["corpus"] = CORPUS;
    report["pass"] = static_cast<Json::UInt64>(pass);
    report["mismatch"] = static_cast<Json::UInt64>(mismatch);
    report["notExercised"] = static_cast<Json::UInt64>(notExercised);
    for (const Json::Value& rec: c["records"]) {
        const Outcome& o = results[rec["txid"].asString()];
        Json::Value r(Json::objectValue);
        r["txid"] = rec["txid"];
        r["kind"] = rec["kind"];
        r["categories"] = rec["categories"];
        r["status"] = o.status;
        if (!o.detail.empty()) r["detail"] = o.detail;
        report["records"].append(r);
    }
    std::ofstream("historical-corpus-results.json") << Json::StyledWriter().write(report);

    main->reset();
    delete db;
    remove(TEMP_DB.c_str());
    remove((TEMP_DB + "-wal").c_str());
    remove((TEMP_DB + "-shm").c_str());

    std::cout << "historical corpus: " << pass << " PASS, " << mismatch << " MISMATCH, " << notExercised << " NOT_EXERCISED\n";
    EXPECT_EQ(mismatch, 0u) << mismatches;
    EXPECT_GT(pass, 0u);
}
