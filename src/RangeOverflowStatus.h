//
// RangeOverflowStatus - what the console dashboard, the web console and /api/status.json show about the
// range-transfer overflow repair (win.159, see DigiAssetConstants::RANGE_OVERFLOW_REPAIR_HEIGHT):
//  - the repair state ChainAnalyzer::phaseRangeOverflowRepair recorded on this start, and
//  - how many units of the four exploited assets this node's records hold, as visible proof.
// All three read it from here, so they cannot disagree.  The maintenance task reads the state from
// /api/status.json and restores a snapshot when it says "needsResync".
//
#ifndef DIGIASSET_CORE_RANGEOVERFLOWSTATUS_H
#define DIGIASSET_CORE_RANGEOVERFLOWSTATUS_H

#include <cstdint>
#include <string>
#include <vector>
#include <jsoncpp/json/value.h>

namespace RangeOverflowStatus {
    //the assets the four range-overflow transactions (blocks 24,782,330 to 24,782,708) created units of
    extern const char* const EXPLOITED_ASSETS[4];

    struct AssetTotal {
        std::string assetId;
        std::string total;   //decimal; exact even past 2^64 (an unrepaired node can hold more than that)
        bool overLimit;      //total is more than 18,446,744,073,709,551,615 - impossible for a real asset
        uint64_t holders;
    };

    /** The exploited assets' totals, recounted at most every 5 minutes; empty until the database is ready. */
    std::vector<AssetTotal> exploitedAssetTotals();

    /** ChainAnalyzer's RANGE_REPAIR_* state, or RANGE_REPAIR_UNKNOWN while the node is still starting. */
    int state();

    /** Machine name for a state: "unknown", "repaired", "needsResync", "off" or "retrying". */
    const char* stateName(int state);

    /** One line for people, e.g. "repaired" or "NEEDS RESYNC - restore a snapshot made with win.159 or later". */
    std::string stateText(int state);

    /** At most 40 characters, for the console dashboard row (the web console shows stateText). */
    std::string stateShortText(int state);

    /** {"state":..., "text":..., "repairFrom":..., "assets":[{"assetId","total","overLimit","holders"}]} */
    Json::Value toJson();

    /** Decimal text of hi * 2^64 + lo (exposed for the unit test). */
    std::string toDecimal128(uint64_t hi, uint64_t lo);
} // namespace RangeOverflowStatus

#endif //DIGIASSET_CORE_RANGEOVERFLOWSTATUS_H
