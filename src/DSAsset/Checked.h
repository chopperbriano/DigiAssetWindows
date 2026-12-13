// DSAsset/Checked.h - checked integer arithmetic and exact decimal amounts (DigiScript Phase 02.1,
// REV-05 and REV-09).
//
// Every sum, difference, product and conversion of native atoms or DigiAsset quantities used
// by the dsasset_* API goes through these helpers.  Nothing wraps: an overflow, a negative
// database value or an amount outside DigiByte Core's monetary range is reported to the caller,
// which fails closed.  Native amounts are bounded by Core's MAX_MONEY (21,000,000,000 DGB,
// DigiByte v9.26.7 src/consensus/amount.h), and the bound applies to every aggregate as well
// as to each value, exactly as Core's CheckTransaction does for outputs
// (bad-txns-txouttotal-toolarge).  The API never relies on Core's mempool to catch it.
#ifndef DIGIASSET_CORE_DSASSET_CHECKED_H
#define DIGIASSET_CORE_DSASSET_CHECKED_H

#include <cstdint>
#include <limits>
#include <string>

namespace DSAsset {
    namespace checked {

        constexpr uint64_t COIN = 100000000ULL;
        constexpr uint64_t MAX_MONEY = 21000000000ULL * COIN;

        inline bool add(uint64_t a, uint64_t b, uint64_t& out) {
            if (b > std::numeric_limits<uint64_t>::max() - a) return false;
            out = a + b;
            return true;
        }

        inline bool sub(uint64_t a, uint64_t b, uint64_t& out) {
            if (b > a) return false;
            out = a - b;
            return true;
        }

        inline bool mul(uint64_t a, uint64_t b, uint64_t& out) {
            if ((a != 0) && (b > std::numeric_limits<uint64_t>::max() / a)) return false;
            out = a * b;
            return true;
        }

        inline bool moneyRange(uint64_t v) { return v <= MAX_MONEY; }

        //a + b where both and the result must be within MAX_MONEY
        inline bool addMoney(uint64_t a, uint64_t b, uint64_t& out) {
            return moneyRange(a) && moneyRange(b) && add(a, b, out) && moneyRange(out);
        }

        //a signed database / JSON integer into an unsigned quantity: negatives are refused
        inline bool nonNegative(int64_t v, uint64_t& out) {
            if (v < 0) return false;
            out = static_cast<uint64_t>(v);
            return true;
        }

        /**
         * Exact decimal DGB amount, as DigiByte Core prints it ("12.34500000"), to atoms.
         * Accepts digits, optionally one '.' followed by 1-8 digits.  Refuses: empty, sign,
         * exponent, whitespace, leading '.', trailing '.', more than 8 fractional digits (a
         * sub-atom amount, even if the extra digits are zero), and anything above MAX_MONEY.
         * No floating point is involved at any step.
         */
        inline bool parseDecimalAtoms(const std::string& s, uint64_t& atoms) {
            if (s.empty() || (s.size() > 40)) return false;
            size_t dot = s.find('.');
            std::string whole = (dot == std::string::npos) ? s : s.substr(0, dot);
            std::string frac = (dot == std::string::npos) ? "" : s.substr(dot + 1);
            if (whole.empty()) return false;
            if ((dot != std::string::npos) && (frac.empty() || (frac.size() > 8))) return false;
            uint64_t w = 0;
            for (char c: whole) {
                if ((c < '0') || (c > '9')) return false;
                if (!mul(w, 10, w) || !add(w, static_cast<uint64_t>(c - '0'), w)) return false;
            }
            uint64_t f = 0;
            for (char c: frac) {
                if ((c < '0') || (c > '9')) return false;
                f = f * 10 + static_cast<uint64_t>(c - '0');
            }
            for (size_t i = frac.size(); i < 8; i++) f *= 10;
            uint64_t out = 0;
            if (!mul(w, COIN, out) || !add(out, f, out) || !moneyRange(out)) return false;
            atoms = out;
            return true;
        }

    } // namespace checked
} // namespace DSAsset

#endif
