//
// Unit tests for the pure money-parsing helpers in AssetWallet: parseAssetAmount
// (display units -> smallest asset units) and dgbToSats (DGB amount -> satoshis).
// These are exactly the functions whose precision/overflow bugs shipped in an
// earlier build, so they get dedicated coverage.
//

#include "gtest/gtest.h"
#include "AssetWallet.h"
#include <jsoncpp/json/value.h>
#include <limits>
#include <random>
#include <string>

using AssetWallet::dgbToSats;
using AssetWallet::parseAssetAmount;
using AssetWallet::satsToDecimal;

// ---- parseAssetAmount ------------------------------------------------------

TEST(ParseAssetAmount, IntegerExact) {
    EXPECT_EQ(parseAssetAmount(Json::Value(5), 0), 5u);
    EXPECT_EQ(parseAssetAmount(Json::Value(5), 2), 500u);
    EXPECT_EQ(parseAssetAmount(Json::Value(1), 8), 100000000u);
}

TEST(ParseAssetAmount, StringDecimal) {
    EXPECT_EQ(parseAssetAmount(Json::Value("1.5"), 2), 150u);
    EXPECT_EQ(parseAssetAmount(Json::Value("0.01"), 2), 1u);
    EXPECT_EQ(parseAssetAmount(Json::Value("1234.5678"), 4), 12345678u);
}

// Regression: a 7-decimal amount passed as a JSON NUMBER must not be rounded to
// 6 decimals. The old to_string(double) path turned 0.0000015 into "0.000002"
// (20 units) - a 33% over-send.
TEST(ParseAssetAmount, SevenDecimalNumberNotTruncated) {
    EXPECT_EQ(parseAssetAmount(Json::Value(0.0000015), 7), 15u);
    EXPECT_EQ(parseAssetAmount(Json::Value(1.2345678), 7), 12345678u);
}

TEST(ParseAssetAmount, SevenDecimalStringExact) {
    EXPECT_EQ(parseAssetAmount(Json::Value("0.0000015"), 7), 15u);
}

TEST(ParseAssetAmount, TooManyDecimalsThrows) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("0.001"), 2)); // 3 decimals on a 2-decimal asset
}

// Regression: a number with more decimals than the asset has was rounded to fit,
// so 1.5 of an asset with no decimals sent 2 and 1.999 of a 2-decimal one sent 2.00.
TEST(ParseAssetAmount, TooManyDecimalsInNumberThrows) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(1.5), 0));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(0.6), 0));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(1.999), 2));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(0.001), 2));
    EXPECT_EQ(parseAssetAmount(Json::Value(5.0), 0), 5u); // whole, so still fine
}

//a double can not hold this many digits
TEST(ParseAssetAmount, NumberTooLongToBeExactIsRefused) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(123456789.1234567), 7));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(1801439850.9481983), 7));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(1801439850.5), 7)); //same double as 1801439850.5000001
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(9007199254740993.0), 0));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(1e300), 0));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(std::numeric_limits<double>::infinity()), 0));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(std::numeric_limits<double>::quiet_NaN()), 0));

    //the same amounts are fine as strings
    EXPECT_EQ(parseAssetAmount(Json::Value("123456789.1234567"), 7), 1234567891234567u);
    EXPECT_EQ(parseAssetAmount(Json::Value("1801439850.5"), 7), 18014398505000000u);
    EXPECT_EQ(parseAssetAmount(Json::Value("9007199254740993"), 0), 9007199254740993u);
}

//0.1 + 0.2 is not 0.3, and it is not for the wallet to decide that it was meant to be
TEST(ParseAssetAmount, InexactNumberIsRefused) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(0.1 + 0.2), 1));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(0.1 + 0.2), 7));
}

//every number of up to 15 digits must give exactly the units its text does
TEST(ParseAssetAmount, NumberMatchesStringUpTo15Digits) {
    std::mt19937_64 random(20261225);
    for (uint8_t decimals = 0; decimals <= 7; decimals++) {
        uint64_t limit = 1;
        for (int digits = 1; digits <= 15; digits++) {
            limit *= 10;
            for (int i = 0; i < 2000; i++) {
                //include the largest of each length, the rest at random
                uint64_t units = (i == 0) ? limit - 1 : (random() % (limit - 1)) + 1;
                std::string text = std::to_string(units);
                if (text.length() <= decimals) text.insert(0, decimals + 1 - text.length(), '0');
                if (decimals > 0) text.insert(text.length() - decimals, ".");
                ASSERT_EQ(parseAssetAmount(Json::Value(std::stod(text)), decimals), units) << text;
                ASSERT_EQ(parseAssetAmount(Json::Value(text), decimals), units) << text;
            }
        }
    }
}

TEST(ParseAssetAmount, ZeroOrNegativeThrows) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(0), 2));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(-1), 2));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("0"), 2));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("0.00"), 2));
}

TEST(ParseAssetAmount, InvalidStringThrows) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("abc"), 2));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("1.2.3"), 2));
}

// Regression: an out-of-range whole part must be rejected BEFORE the *10^decimals
// multiply. 1844674407371 * 10^7 overflows uint64 and would wrap to 448384 (a
// valid-looking small count) without the pre-multiply guard.
TEST(ParseAssetAmount, OverflowRejectedNotWrapped) {
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value("1844674407371"), 7));
    EXPECT_ANY_THROW(parseAssetAmount(Json::Value(static_cast<Json::Int64>(1844674407371LL)), 7));
}

// ---- dgbToSats (used by sendmany's same-address merge) ---------------------

TEST(DgbToSats, NumberAndString) {
    EXPECT_EQ(dgbToSats(Json::Value("1.0")), 100000000);
    EXPECT_EQ(dgbToSats(Json::Value(0.1)), 10000000);
    EXPECT_EQ(dgbToSats(Json::Value("0.00000001")), 1);
    EXPECT_EQ(dgbToSats(Json::Value(5)), 500000000);
}

// The merge regression: 0.1 + 0.2 summed as doubles = 0.30000000000000004, which
// Core rejects. Summing in sats is exact and re-serializes to a valid amount.
TEST(DgbToSats, ExactMergeAvoidsFloatArtifact) {
    int64_t merged = dgbToSats(Json::Value(0.1)) + dgbToSats(Json::Value(0.2));
    EXPECT_EQ(merged, 30000000);
    EXPECT_EQ(satsToDecimal(static_cast<uint64_t>(merged)), "0.30000000");
}

TEST(DgbToSats, RejectsBadAmounts) {
    EXPECT_ANY_THROW(dgbToSats(Json::Value("-1.0")));       // negative
    EXPECT_ANY_THROW(dgbToSats(Json::Value("1.234567891"))); // 9 decimals
    EXPECT_ANY_THROW(dgbToSats(Json::Value("abc")));
    EXPECT_ANY_THROW(dgbToSats(Json::Value(Json::arrayValue)));
}
