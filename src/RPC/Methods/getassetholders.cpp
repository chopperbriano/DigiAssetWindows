//
// Created by mctrivia on 17/03/24.
//
// RPC method "getassetholders": implements the JSON-RPC handler that lists every
// address currently holding a given DigiAsset together with the quantity each holds.
// Registered with the node's RPC server and used by explorers/wallets to enumerate
// an asset's holder distribution. Part of the node deployable (DigiAssetWindows.exe).
//

#include "AppMain.h"
#include "RPC/Response.h"
#include "RPC/Server.h"
#include <algorithm>
#include <jsoncpp/json/value.h>

namespace RPC {
    namespace Methods {
        namespace {
            ///holders returned when the caller gives no limit.  Covers every ordinary asset in one
            ///call; the few with more are paged with limit/offset instead of being built into one
            ///enormous answer on an rpc thread
            const int64_t DEFAULT_HOLDER_LIMIT = 10000;

            //reads optional params[index] as a non-negative integer, or returns defaultValue
            int64_t optionalCount(const Json::Value& params, Json::ArrayIndex index, int64_t defaultValue) {
                if (params.size() <= index || params[index].isNull()) return defaultValue;
                if (!params[index].isIntegral() || (params[index].asInt64() < 0)) {
                    throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params: limit and offset must be non-negative integers");
                }
                return params[index].asInt64();
            }

            [[noreturn]] void rejectDigiByte() {
                throw DigiByteException(RPC_INVALID_PARAMS,
                                        "getassetholders does not list DigiByte (assetIndex 1) holders - that is every "
                                        "address on the chain. Use DigiByte Core for DGB balances.");
            }
        } // namespace

        /**
        * Returns an object containing addresses(keys) holding an asset and how many they have(values),
        * in address order
        *  params[0] - assetIndex(unsigned int) or assetId(string).  DigiByte itself (assetIndex 1) is refused
        *  params[1] - optional limit: most holders to return (default 10000, 0 = no limit)
        *  params[2] - optional offset: holders to skip first (default 0), for paging past the limit
        */
        extern const Response getassetholders(const Json::Value& params) {
            if ((params.size() < 1) || (params.size() > 3)) throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");
            int64_t limit = optionalCount(params, 1, DEFAULT_HOLDER_LIMIT);
            if (limit == 0) limit = -1; //sqlite: no limit
            int64_t offset = optionalCount(params, 2, 0);

            //look up holders
            Database* db = AppMain::GetInstance()->getDatabase();
            vector<AssetHolder> holders;
            if (params[0].isUInt()) {
                if (params[0].asUInt() == 1) rejectDigiByte();
                holders = db->getAssetHolders(params[0].asUInt(), limit, offset);
            } else if (params[0].isString()) {
                vector<uint64_t> indexes = db->getAssetIndexes(params[0].asString());
                if (std::find(indexes.begin(), indexes.end(), 1) != indexes.end()) rejectDigiByte();
                holders = db->getAssetHolders(params[0].asString(), limit, offset);
            } else {
                throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");
            }

            //convert to an object
            Value result = Json::objectValue;
            for (const auto& holder: holders) {
                result[holder.address] = Json::Value::UInt64(holder.count);
            }

            //return response
            Response response;
            response.setResult(result);
            return response;
        }

    }
}
