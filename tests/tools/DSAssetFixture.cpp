//
// DSAssetFixture - TEST-ONLY helper for the DSIP-0001 regtest integration suite.
//
// Prints the DigiAsset issuance OP_RETURN payload that the EXISTING builder
// (DigiByteTransaction::setIssuance / addDigiAssetOutput / encodeAssetOpReturn) produces, so
// regtest fixtures use the real encoder instead of a re-implementation.  The payload assigns the
// whole issued quantity to output 0; the caller builds and funds the native transaction with
// DigiByte Core (regtest only).  Never built into the node; never used on a public network.
//
// usage: DSAssetFixture issue <count> <decimals 0-7> <locked 0|1> <aggregable|hybrid|dispersed> [expiry <height>]
//
#include "DigiAsset.h"
#include "DigiAssetRules.h"
#include "DigiByteTransaction.h"
#include <iostream>
#include <string>

int main(int argc, char* argv[]) {
    try {
        if ((argc != 6) && (argc != 8)) throw std::runtime_error("bad arguments");
        if (std::string(argv[1]) != "issue") throw std::runtime_error("only 'issue' is supported");
        uint64_t count = std::stoull(argv[2]);
        unsigned char decimals = static_cast<unsigned char>(std::stoul(argv[3]));
        bool locked = std::string(argv[4]) == "1";
        std::string agg = argv[5];
        unsigned char aggregation = (agg == "aggregable") ? DigiAsset::AGGREGABLE
                                    : (agg == "hybrid")   ? DigiAsset::HYBRID
                                    : (agg == "dispersed") ? DigiAsset::DISPERSED
                                                           : throw std::runtime_error("bad aggregation");
        DigiAssetRules rules;
        std::string cid;
        if (argc == 8) {
            if (std::string(argv[6]) != "expiry") throw std::runtime_error("only the expiry rule is supported");
            rules.setExpiry(std::stoull(argv[7]));
            cid = "bafkreibq35mdomkc56ppqgvblb4aqdvormcdo74jhcigzbgulwwsoz7hmy"; //CIDv1 (encoder rejects v0); rules need a metadata hash; no IPFS fetch happens
        }
        DigiAsset asset(cid, count, decimals, locked, aggregation, rules);
        DigiByteTransaction tx;
        tx.setIssuance(asset);
        tx.addDigiAssetOutput("fixture-output-0", {asset});
        if (!rules.empty()) tx.addRuleOutputs();
        std::cout << tx.encodeAssetOpReturn() << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "DSAssetFixture: " << e.what() << "\n"
                  << "usage: DSAssetFixture issue <count> <decimals> <locked 0|1> <aggregable|hybrid|dispersed> [expiry <height>]\n";
        return 2;
    }
}
