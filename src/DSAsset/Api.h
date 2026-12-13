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
#include <string>

namespace DSAsset {

    constexpr const char* API_VERSION = "1";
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

} // namespace DSAsset

#endif
