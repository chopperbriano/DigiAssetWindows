//
// Created by mctrivia on 11/04/24.
//
// RPC method handler: "asyncclear".
//
// Part of the node's JSON-RPC surface. Async RPC results are cached on disk as
// files under cache/ keyed by a hash of the original call (method + params).
// This handler deletes the cached result for a given async call so it can be
// re-run (see asyncstart to queue a job and asyncget to fetch its result).
//

#include "AppMain.h"
#include "RPC/Response.h"
#include "RPC/Server.h"
#include "crypto/SHA256.h"
#include "utils.h"
#include <fstream>
#include <iostream>
#include <jsoncpp/json/value.h>

namespace RPC {
    namespace Methods {
        /**
         * Clears the results of an asyncronous call
         *
         * Input Parameters:
         *  params[0] - method name
         *  params[1] - param1
         *  params[2] - param2
         *  ...
         */
        extern const Response asyncclear(const Json::Value& params) {
            if ((params.size() < 1) || (!params[0].isString())) throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params");
            //the method name becomes part of a file name under cache/
            if (!Server::isValidMethodName(params[0].asString())) throw DigiByteException(RPC_INVALID_PARAMS, "Invalid params: invalid method name");

            //compute file name
            string method = params[0].asString();
            Json::FastWriter writer;
            string key = writer.write(params);
            SHA256 sha256;
            sha256.update(key);
            auto sha256Digest = sha256.digest();
            std::string filename = "cache/" + method + "_" + SHA256::toString(sha256Digest) + ".json";

            // Check if the file exists
            Response response;
            response.setBlocksGoodFor(-1); //do not cache
            if (!utils::fileExists(filename)) {
                response.setResult(false); // File does not exist
                return response;
            }

            //delete file
            std::remove(filename.c_str());
            response.setResult(true);
            return response;
        }

    } // namespace Methods
} // namespace RPC