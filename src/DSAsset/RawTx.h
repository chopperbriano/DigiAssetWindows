// DSAsset/RawTx.h - exact parser for serialized DigiByte transactions (DSIP-0001).
// Used by the inspector so outpoints, scripts and atom values come from the actual bytes,
// never from a floating point JSON value or from the builder that produced them.
#ifndef DIGIASSET_CORE_DSASSET_RAWTX_H
#define DIGIASSET_CORE_DSASSET_RAWTX_H

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace DSAsset {

    struct RawTxIn {
        std::string prevTxid; //display (reversed) hex
        uint32_t prevVout = 0;
        std::string scriptSigHex;
        uint32_t sequence = 0;
        std::vector<std::string> witness; //hex items
    };

    struct RawTxOut {
        uint64_t atoms = 0;
        std::string scriptPubKeyHex;
    };

    struct RawTx {
        int32_t version = 0;
        std::vector<RawTxIn> vin;
        std::vector<RawTxOut> vout;
        uint32_t locktime = 0;
        bool hasWitness = false;
        std::string txid; //display hex of the non-witness serialization hash
        std::string wtxid; //display hex of the full serialization hash (== txid without witness); REV-18
    };

    class RawTxError : public std::runtime_error {
    public:
        explicit RawTxError(const std::string& m) : std::runtime_error(m) {}
    };

    //throws RawTxError on anything malformed, non-canonical or trailing
    RawTx parseRawTransaction(const std::string& hex, size_t maxBytes);

    bool isLowerHex(const std::string& s);
    std::string reverseHex(const std::string& hex);

} // namespace DSAsset

#endif
