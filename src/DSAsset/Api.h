// DSAsset/Api.h - the versioned dsasset_* asset-node API (DSIP-0001 §3, §4).
//
// These are DigiAssetWindows extension methods, NOT DigiByte Core RPCs.  They are served only
// by the dedicated loopback listener (RPC::Server in DSAsset mode), never by the main asset RPC
// port, are never cached and never forwarded to DigiByte Core.  Every method is read-only:
// no wallet selection, funding, unlocking, signing, reservation or broadcast, and no write to
// chain.db.  Answers are local index evidence, not a proof of consensus-enforced DigiAsset
// validity.
#ifndef DIGIASSET_CORE_DSASSET_API_H
#define DIGIASSET_CORE_DSASSET_API_H

#include <jsoncpp/json/value.h>
#include <cstddef>
#include <exception>
#include <map>
#include <string>

namespace DSAsset {

    //v2 (DigiScript Phase 02.1): complete anchors (REV-08), lineage-verified eligibility (REV-07),
    //inspection profiles (REV-12), exact amounts (REV-09), checked arithmetic (REV-05),
    //coverage and history completeness on every anchored answer (REV-06).  v1 is not served.
    constexpr const char* API_VERSION = "2";
    //chain.db identity schema written by this binary (dsidentity)
    constexpr const char* SCHEMA_VERSION = "dsip0001-2";
    //what the indexer's decoding means; changes only when DigiAsset decoding semantics change.
    //A database indexed under other semantics is refused (DECODER_MISMATCH), never reinterpreted.
    //"/2" (win.165 merge): range-transfer totals that overflow 64 bits are invalid transfers at EVERY height (upstream fix,
    //DigiAsset Core / win.159), and the asset safety rules apply from block 24,900,000.  An index decoded as "/1" may hold
    //units a wrapped transfer created, so dsBindIdentity refuses to reuse it: reindex.
    constexpr const char* DECODER_SEMANTICS = "digiasset-core-historical/2";
    constexpr const char* ASSET_PROFILE = "rule-free locked aggregable v3 DigiAsset transfer";

    //JSON-RPC error codes used by the listener
    constexpr int ERR_INVALID_REQUEST = -32600;
    constexpr int ERR_METHOD_NOT_FOUND = -32601;
    constexpr int ERR_INVALID_PARAMS = -32602;
    constexpr int ERR_PARSE = -32700;
    constexpr int ERR_REJECTED = -32050;    //chain / index state refuses the request (see diagnostic)
    constexpr int ERR_UNAVAILABLE = -32051; //node not ready (no Core, no database, profile unsupported)

    //request limits (also published by dsasset_capabilities)
    constexpr size_t MAX_BODY_BYTES = 256 * 1024;
    constexpr size_t MAX_OUTPOINTS = 64;
    constexpr size_t MAX_PLAN_OUTPUTS = 31; //asset transfer instructions address outputs 0-31
    constexpr size_t MAX_ASSETS_PER_OUTPUT = 8;
    constexpr size_t MAX_RAW_TX_BYTES = 100000; //Core's standard weight limit is 400000 WU
    constexpr size_t MAX_ADDRESS_CHARS = 128;
    constexpr size_t MAX_JSON_DEPTH = 16;
    constexpr size_t MAX_LINEAGE_TXS = 64; //transactions replayed per request to prove eligibility

    class ApiError : public std::exception {
        std::string _what;

    public:
        int code;
        std::string diagnostic;
        std::string message;
        ApiError(int c, std::string d, std::string m)
            : code(c), diagnostic(std::move(d)), message(std::move(m)) {
            _what = diagnostic + ": " + message;
        }
        const char* what() const noexcept override { return _what.c_str(); }
    };

    bool isMethod(const std::string& method);

    //runs one call.  params is the JSON-RPC "params" member (must be [ {object} ]).  Throws
    //ApiError for request-level failures; semantic outcomes are returned with status
    //"OK" or "REJECTED" and a diagnostics array.
    Json::Value dispatch(const std::string& method, const Json::Value& params);

    std::string decoderCommit();

    //the fields a client commits to; anchorId is a SHA-256 over all of them (REV-08)
    struct AnchorFields {
        std::string networkGenesis;
        std::string height;
        std::string hash;
        std::string generation;
        std::string dbInstanceId;
        std::string schemaVersion;
        std::string decoderSemantics;
        std::string decoderCommit;
        std::string indexedDecoderCommits;
    };
    std::string anchorId(const AnchorFields& fields);

    //REV-10: recognized script types versus proven asset paths (published by dsasset_capabilities)
    struct ScriptCapability {
        bool recognized;
        bool dgbInputs;
        bool dgbOutputs;
        bool assetInputs;
        bool assetOutputs;
        bool recovery;
        bool contractFunding;
        bool experimental = false; //asset path enabled by dsassetexperimentalassetscripts (regtest only)
    };
    std::map<std::string, ScriptCapability> scriptCapabilities();

    //Phase 03: regtest-only, per script type and per path.  spec is a comma separated list of
    //"type" (receive and spend), "type:receive" or "type:spend".  Refused on any other network
    //profile, for unknown types and for types whose asset path is already proven.  Call once,
    //before the listener starts.
    bool setExperimentalAssetScripts(const std::string& spec, std::string& why);

    //REV-14: lineage checkpoints beside chain.db (default on)
    void setLineageCheckpoints(bool enabled);

    //Phase 03.1: full-history verification profile.  The database flag that binds an index to it
    //(set by main before the chain analyzer starts; once set, ChainAnalyzer::phasePrune never prunes)
    constexpr const char* FULL_HISTORY_FLAG = "dsassetFullHistory";
    //"standard" (default: pruned history is refused per request, P03-C01) or "fullhistory" (every
    //anchored request additionally requires an index that never pruned and a Core node that is
    //unpruned with a synced -txindex).  Call once, before the listener starts.
    bool setVerificationProfile(const std::string& name, std::string& why);
    bool fullHistoryProfile();

} // namespace DSAsset

#endif
