//
// Created by mctrivia on 17/03/24.
//
// RPC method "sendmany".
// Node-side JSON-RPC handler that mirrors DigiByte Core's "sendmany" but adds
// DigiByte Domain support: any recipient key that is a domain is resolved to
// its address (amounts merged if the resolved address already appears) before
// the modified params are forwarded to DigiByte Core's wallet. Result is passed
// straight back to the caller. Dispatched by the node's RPC server.

#include "AppMain.h"
#include "AssetWallet.h"
#include "DigiByteDomain.h"
#include "RPC/Response.h"
#include "RPC/Server.h"
#include <jsoncpp/json/value.h>

namespace RPC {
    namespace Methods {
        /**
        * params - see https://developer.bitcoin.org/reference/rpc/sendmany.html
        * only difference is we now accept domains
        */
        extern const Response sendmany(const Json::Value& params) {
            if (params.size() < 2 || params.size() > 9) {
                throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");
            }
            if (!params[1].isObject()) throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");

            //check if any domains in outputs
            std::vector<std::string> keysToRemove;
            Value newParams = params;
            for (auto it = newParams[1].begin(); it != newParams[1].end(); ++it) {
                std::string key = it.name();
                Json::Value value = *it;

                if (DigiByteDomain::isDomain(key)) {
                    //change the domain into an address
                    string newKey = DigiByteDomain::getAddress(key);
                    if (newParams[1].isMember(newKey)) {
                        // Merge exactly in satoshis (no double rounding, handles
                        // string amounts) and emit a valid 8-decimal amount string.
                        int64_t merged = AssetWallet::dgbToSats(newParams[1][newKey]) + AssetWallet::dgbToSats(value);
                        newParams[1][newKey] = AssetWallet::satsToDecimal((uint64_t) merged);
                    } else {
                        newParams[1][newKey] = value;
                    }

                    // Mark the old key for removal
                    keysToRemove.push_back(key);
                }
            }

            // Remove the old keys
            for (const auto& key: keysToRemove) {
                newParams[1].removeMember(key);
            }

            //send modified params to wallet
            Json::Value result=AssetWallet::sendProtectingAssets("sendmany", newParams); //asset coins locked so they can't pay as DGB

            //return response
            Response response;
            response.setResult(result);
            response.setBlocksGoodFor(-1); //do not cache
            return response;
        }

    }
}