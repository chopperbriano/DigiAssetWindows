// RangeTransferOverflowTest.cpp - a range transfer must never wrap its total around 2^64 (23 Dec 2026).
//
// DigiByteTransaction::decodeAssetTransfer took (lastOutput + 1) * amount units from the inputs of a range
// transfer and credited each output with amount. In 64-bit arithmetic that product wrapped: on mainnet a range
// transfer of 17,979,282,722,913,793 units to 1,026 outputs took 2 units and credited 1,026 outputs with
// 17,979,282,722,913,793 each, creating units of locked assets from nothing (La6Chqjmkfym..., La5hRP2j...,
// La3cy4DF...; first seen in 3b57f6bd430be307a6ceec5f20b4ea23ab5ef7e7f657c232a35b63c674372214, block 24,782,330).
// The decoder now uses SafeMath and treats a total that does not fit as an invalid transfer.
// Needs nothing running.

#include "BitIO.h"
#include "SafeMath.h"
#include "gtest/gtest.h"
#include <cstdint>
#include <limits>
#include <vector>

namespace {
    const uint64_t EXPLOIT_AMOUNT = 17979282722913793ULL;  // decoded from the on-chain bytes below
    const uint64_t MAX = std::numeric_limits<uint64_t>::max();
}

// The amount as it is written on chain: the 7-byte fixed-precision form ff e0 0f f8 03 fe 01
// (op_return 6a0c 4441 03 15 01 ffe00ff803fe01 in deb1bbbb...).
TEST(RangeTransferOverflow, TheOnChainAmountDecodes) {
    BitIO data(std::vector<uint8_t>{0xff, 0xe0, 0x0f, 0xf8, 0x03, 0xfe, 0x01});
    data.movePositionToBeginning();
    EXPECT_EQ(data.getFixedPrecision(), EXPLOIT_AMOUNT);
}

// What the old code computed: the total wrapped to 2 (1,026 outputs; every multiple of 1,026 wraps small).
TEST(RangeTransferOverflow, TheOldArithmeticWrapped) {
    EXPECT_EQ(static_cast<uint64_t>(1026) * EXPLOIT_AMOUNT, 2u);
    EXPECT_EQ(static_cast<uint64_t>(4096) * 4503599627370496ULL, 0u);  // 2^52 to 4,096 outputs: takes nothing
}

// The exploit transfers are refused: no total, so the decoder throws exceptionInvalidTransfer.
TEST(RangeTransferOverflow, ExploitTotalsAreRefused) {
    uint64_t total = 12345;
    EXPECT_FALSE(SafeMath::transferTotal(true, 1025, EXPLOIT_AMOUNT, total));  // outputs 0..1025
    EXPECT_FALSE(SafeMath::transferTotal(true, 2051, EXPLOIT_AMOUNT, total));  // outputs 0..2051: wrapped to 4
    EXPECT_FALSE(SafeMath::transferTotal(true, 4095, 4503599627370496ULL, total));
    EXPECT_FALSE(SafeMath::transferTotal(true, 8191, MAX / 8191, total));
    EXPECT_EQ(total, 12345u);  // untouched on refusal
}

// Ordinary transfers are unchanged.
TEST(RangeTransferOverflow, OrdinaryTotalsAreUnchanged) {
    uint64_t total = 0;
    EXPECT_TRUE(SafeMath::transferTotal(false, 7, EXPLOIT_AMOUNT, total));  // single output: just the amount
    EXPECT_EQ(total, EXPLOIT_AMOUNT);
    EXPECT_TRUE(SafeMath::transferTotal(true, 2, 5, total));                  // outputs 0..2, 5 each
    EXPECT_EQ(total, 15u);
    EXPECT_TRUE(SafeMath::transferTotal(true, 8191, 1000000, total));        // the widest range
    EXPECT_EQ(total, 8192000000u);
    EXPECT_TRUE(SafeMath::transferTotal(true, 0, MAX, total));              // one output, the largest count
    EXPECT_EQ(total, MAX);
    EXPECT_TRUE(SafeMath::transferTotal(true, 1, MAX / 2, total));          // exactly fits
    EXPECT_EQ(total, (MAX / 2) * 2);
}

TEST(RangeTransferOverflow, MultiplyAndAddReportOverflow) {
    uint64_t out = 7;
    EXPECT_TRUE(SafeMath::multiply(0, MAX, out));
    EXPECT_EQ(out, 0u);
    EXPECT_FALSE(SafeMath::multiply(2, MAX / 2 + 1, out));
    EXPECT_TRUE(SafeMath::add(MAX - 1, 1, out));
    EXPECT_EQ(out, MAX);
    out = 9;
    EXPECT_FALSE(SafeMath::add(MAX, 1, out));
    EXPECT_EQ(out, 9u);
}

