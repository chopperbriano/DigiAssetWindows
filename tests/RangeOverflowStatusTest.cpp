//
// RangeOverflowStatusTest - the repair status the dashboard, web console and /api/status.json show.
// Needs nothing running.
//
#include "ChainAnalyzer.h"
#include "RangeOverflowStatus.h"
#include "gtest/gtest.h"

//An unrepaired node can hold more than 2^64 units of an exploited asset: the total must still read exactly.
TEST(RangeOverflowStatus, TotalsPast64BitsReadExactly) {
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(0, 0), "0");
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(0, 18446744073709551615ULL), "18446744073709551615");
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(1, 0), "18446744073709551616");
    //La5sxp... before the repair: 1,026 x 17,979,282,722,913,793 = 2^64 + 2
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(1, 2), "18446744073709551618");
    //La3cy4... before the repair, as measured on the snapshot node
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(1, 9998), "18446744073709561614");
    EXPECT_EQ(RangeOverflowStatus::toDecimal128(18446744073709551615ULL, 18446744073709551615ULL),
              "340282366920938463463374607431768211455");
}

//The maintenance task acts on these exact names in /api/status.json: they must not change.
TEST(RangeOverflowStatus, StateNamesAreStable) {
    EXPECT_STREQ(RangeOverflowStatus::stateName(ChainAnalyzer::RANGE_REPAIR_DONE), "repaired");
    EXPECT_STREQ(RangeOverflowStatus::stateName(ChainAnalyzer::RANGE_REPAIR_NEEDS_RESYNC), "needsResync");
    EXPECT_STREQ(RangeOverflowStatus::stateName(ChainAnalyzer::RANGE_REPAIR_OFF), "off");
    EXPECT_STREQ(RangeOverflowStatus::stateName(ChainAnalyzer::RANGE_REPAIR_RETRYING), "retrying");
    EXPECT_STREQ(RangeOverflowStatus::stateName(ChainAnalyzer::RANGE_REPAIR_UNKNOWN), "unknown");
}

//The dashboard row is "  Asset fix:      <text> (range-transfer overflow)": wider than the console, it wraps
//and overwrites the row below (seen on a pruned node running win.161).
TEST(RangeOverflowStatus, DashboardTextFitsTheRow) {
    for (int state = ChainAnalyzer::RANGE_REPAIR_UNKNOWN; state <= ChainAnalyzer::RANGE_REPAIR_RETRYING; state++) {
        EXPECT_LE(RangeOverflowStatus::stateShortText(state).size(), 40u) << state;
    }
}

TEST(RangeOverflowStatus, ExploitedAssetsAreTheFour) {
    EXPECT_STREQ(RangeOverflowStatus::EXPLOITED_ASSETS[0], "La6ChqjmkfymGbEGoga85Gfb3Rwh62RE14rLbr");
    EXPECT_STREQ(RangeOverflowStatus::EXPLOITED_ASSETS[3], "La5sxpCsyJx6CiJfq4F3ioGZDtSMHNF4BofNQN");
}
