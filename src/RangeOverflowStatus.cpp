//
// RangeOverflowStatus.cpp - see RangeOverflowStatus.h.
//
#include "RangeOverflowStatus.h"
#include "AppMain.h"
#include "ChainAnalyzer.h"
#include "Database.h"
#include "DigiAssetConstants.h"
#include <chrono>
#include <mutex>

namespace RangeOverflowStatus {
    const char* const EXPLOITED_ASSETS[4] = {
            "La6ChqjmkfymGbEGoga85Gfb3Rwh62RE14rLbr",
            "La5hRP2jBxTyjTSj1FBVWKwGS6VH5JWR22tGDb",
            "La3cy4DFrf4q6WiPrDRU4zpj6YWTjy1hiuLtSt",
            "La5sxpCsyJx6CiJfq4F3ioGZDtSMHNF4BofNQN"};

    std::string toDecimal128(uint64_t hi, uint64_t lo) {
        if (hi == 0) return std::to_string(lo);
        //long division by 10 over four 32-bit limbs, most significant first
        uint32_t limbs[4] = {static_cast<uint32_t>(hi >> 32), static_cast<uint32_t>(hi),
                             static_cast<uint32_t>(lo >> 32), static_cast<uint32_t>(lo)};
        std::string digits;
        while (limbs[0] || limbs[1] || limbs[2] || limbs[3]) {
            uint64_t remainder = 0;
            for (uint32_t& limb: limbs) {
                uint64_t current = (remainder << 32) | limb;
                limb = static_cast<uint32_t>(current / 10);
                remainder = current % 10;
            }
            digits.insert(digits.begin(), static_cast<char>('0' + remainder));
        }
        return digits;
    }

    std::vector<AssetTotal> exploitedAssetTotals() {
        static std::mutex cacheMutex;
        static std::vector<AssetTotal> cached;
        static std::chrono::steady_clock::time_point counted;
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto now = std::chrono::steady_clock::now();
        if (!cached.empty() && (now - counted < std::chrono::minutes(5))) return cached;

        Database* db = AppMain::GetInstance()->getDatabaseIfSet();
        if (db == nullptr) return {};
        std::vector<AssetTotal> totals;
        try {
            for (const char* assetId: EXPLOITED_ASSETS) {
                uint64_t hi = 0, lo = 0;
                std::vector<AssetHolder> holders = db->getAssetHolders(std::string(assetId), -1, 0);
                for (const AssetHolder& holder: holders) {
                    uint64_t before = lo;
                    lo += holder.count;
                    if (lo < before) hi++; //carried past 2^64
                }
                AssetTotal total;
                total.assetId = assetId;
                total.total = toDecimal128(hi, lo);
                total.overLimit = (hi > 0);
                total.holders = holders.size();
                totals.push_back(total);
            }
        } catch (...) {
            return cached; //database busy or still opening: keep the last count
        }
        cached = totals;
        counted = now;
        return cached;
    }

    int state() {
        ChainAnalyzer* analyzer = AppMain::GetInstance()->getChainAnalyzerIfSet();
        return analyzer ? analyzer->getRangeOverflowRepairState() : ChainAnalyzer::RANGE_REPAIR_UNKNOWN;
    }

    const char* stateName(int state) {
        switch (state) {
            case ChainAnalyzer::RANGE_REPAIR_DONE:
                return "repaired";
            case ChainAnalyzer::RANGE_REPAIR_NEEDS_RESYNC:
                return "needsResync";
            case ChainAnalyzer::RANGE_REPAIR_OFF:
                return "off";
            case ChainAnalyzer::RANGE_REPAIR_RETRYING:
                return "retrying";
            default:
                return "unknown";
        }
    }

    std::string stateText(int state) {
        switch (state) {
            case ChainAnalyzer::RANGE_REPAIR_DONE:
                return "repaired";
            case ChainAnalyzer::RANGE_REPAIR_NEEDS_RESYNC:
                return "NEEDS RESYNC - pruned too far to repair; restore a snapshot made with win.159 or later";
            case ChainAnalyzer::RANGE_REPAIR_OFF:
                return "repair turned off (rangeoverflowrepairfrom=0)";
            case ChainAnalyzer::RANGE_REPAIR_RETRYING:
                return "the repair's rewind failed; it is retried on the next start";
            default:
                return "checking...";
        }
    }

    std::string stateShortText(int state) {
        switch (state) {
            case ChainAnalyzer::RANGE_REPAIR_DONE:
                return "repaired";
            case ChainAnalyzer::RANGE_REPAIR_NEEDS_RESYNC:
                return "NEEDS RESYNC - restore the snapshot";
            case ChainAnalyzer::RANGE_REPAIR_OFF:
                return "repair turned off";
            case ChainAnalyzer::RANGE_REPAIR_RETRYING:
                return "rewind failed - retried next start";
            default:
                return "checking...";
        }
    }

    Json::Value toJson() {
        Json::Value root;
        int current = state();
        root["state"] = stateName(current);
        root["text"] = stateText(current);
        root["repairFrom"] = static_cast<Json::UInt>(DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT);
        Json::Value assets(Json::arrayValue);
        for (const AssetTotal& total: exploitedAssetTotals()) {
            Json::Value item;
            item["assetId"] = total.assetId;
            item["total"] = total.total; //text: it can pass 2^64 on a node that is not repaired
            item["overLimit"] = total.overLimit;
            item["holders"] = static_cast<Json::UInt64>(total.holders);
            assets.append(item);
        }
        root["assets"] = assets;
        return root;
    }
} // namespace RangeOverflowStatus
