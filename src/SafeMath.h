//
// SafeMath.h - 64-bit unit-count arithmetic that cannot wrap around.
//
// Asset counts are uint64_t and come straight from transaction data anyone can write. Plain C++ arithmetic on
// them wraps silently, and a wrapped product decides how many units a transfer takes from its inputs. On
// 22 Dec 2026 a range transfer of 17,979,282,722,913,793 units to 1,026 outputs computed (1026 x amount) mod 2^64
// = 2: the transfer took 2 real units and credited every one of the 1,026 outputs with 17,979,282,722,913,793,
// minting units of locked assets out of nothing. These helpers report the overflow instead, so the caller can
// treat the transfer as invalid.
//

#ifndef DIGIASSET_CORE_SAFEMATH_H
#define DIGIASSET_CORE_SAFEMATH_H

#include <cstdint>
#include <limits>

namespace SafeMath {

    /** a * b into out; false (out untouched) if the true product does not fit in 64 bits. */
    inline bool multiply(uint64_t a, uint64_t b, uint64_t& out) {
        if ((a != 0) && (b > std::numeric_limits<uint64_t>::max() / a)) return false;
        out = a * b;
        return true;
    }

    /** a + b into out; false (out untouched) if the true sum does not fit in 64 bits. */
    inline bool add(uint64_t a, uint64_t b, uint64_t& out) {
        if (b > std::numeric_limits<uint64_t>::max() - a) return false;
        out = a + b;
        return true;
    }

    /**
     * floor(count * numerator / 256) without the intermediate product overflowing (the percent-mode share of a
     * transfer; numerator is 1..256). Exactly equal to the plain formula whenever that one does not overflow:
     * count = 256q + r, so count*n/256 = q*n + r*n/256.
     */
    inline uint64_t shareOf256(uint64_t count, uint32_t numerator) {
        return (count / 256) * numerator + ((count % 256) * numerator) / 256;
    }

    /**
     * The units a transfer instruction takes from its inputs: amount for a single output, (lastOutput + 1) * amount
     * for a range (outputs 0..lastOutput each receive amount). False if that total does not fit in 64 bits: the
     * instruction is then invalid, never wrapped.
     */
    inline bool transferTotal(bool range, uint16_t lastOutput, uint64_t amount, uint64_t& total) {
        if (!range) {
            total = amount;
            return true;
        }
        return multiply(static_cast<uint64_t>(lastOutput) + 1, amount, total);
    }

} // namespace SafeMath

#endif //DIGIASSET_CORE_SAFEMATH_H
