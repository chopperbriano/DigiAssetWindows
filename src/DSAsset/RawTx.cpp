// DSAsset/RawTx.cpp - see RawTx.h
#include "DSAsset/RawTx.h"
#include "crypto/SHA256.h"
#include <array>

namespace DSAsset {

    namespace {
        const char* HEX = "0123456789abcdef";

        std::string toHex(const uint8_t* p, size_t n) {
            std::string out;
            out.reserve(n * 2);
            for (size_t i = 0; i < n; i++) {
                out.push_back(HEX[p[i] >> 4]);
                out.push_back(HEX[p[i] & 0x0f]);
            }
            return out;
        }

        class Reader {
            const std::vector<uint8_t>& _b;
            size_t _p = 0;

        public:
            explicit Reader(const std::vector<uint8_t>& b) : _b(b) {}
            size_t pos() const { return _p; }
            bool done() const { return _p == _b.size(); }
            const uint8_t* need(size_t n) {
                if ((_b.size() - _p) < n) throw RawTxError("truncated transaction");
                const uint8_t* r = _b.data() + _p;
                _p += n;
                return r;
            }
            uint8_t u8() { return *need(1); }
            uint32_t u32() {
                const uint8_t* p = need(4);
                return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            }
            uint64_t u64() {
                uint64_t lo = u32();
                uint64_t hi = u32();
                return lo | (hi << 32);
            }
            //canonical CompactSize only (non-minimal encodings are rejected, as Core does)
            uint64_t compact() {
                uint8_t f = u8();
                if (f < 0xfd) return f;
                if (f == 0xfd) {
                    const uint8_t* p = need(2);
                    uint64_t v = uint64_t(p[0]) | (uint64_t(p[1]) << 8);
                    if (v < 0xfd) throw RawTxError("non-canonical compact size");
                    return v;
                }
                if (f == 0xfe) {
                    uint64_t v = u32();
                    if (v < 0x10000) throw RawTxError("non-canonical compact size");
                    return v;
                }
                uint64_t v = u64();
                if (v < 0x100000000ULL) throw RawTxError("non-canonical compact size");
                return v;
            }
            std::string bytesHex(size_t limit) {
                uint64_t n = compact();
                if (n > limit) throw RawTxError("element too large");
                return toHex(need(static_cast<size_t>(n)), static_cast<size_t>(n));
            }
        };

        std::vector<uint8_t> fromHex(const std::string& hex) {
            std::vector<uint8_t> out;
            out.reserve(hex.size() / 2);
            auto val = [](char c) -> int {
                if ((c >= '0') && (c <= '9')) return c - '0';
                if ((c >= 'a') && (c <= 'f')) return c - 'a' + 10;
                return -1;
            };
            for (size_t i = 0; i < hex.size(); i += 2) {
                int hi = val(hex[i]);
                int lo = val(hex[i + 1]);
                if ((hi < 0) || (lo < 0)) throw RawTxError("raw transaction must be lowercase hex");
                out.push_back(static_cast<uint8_t>((hi << 4) | lo));
            }
            return out;
        }

        void putU32(std::vector<uint8_t>& v, uint32_t x) {
            for (int i = 0; i < 4; i++) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
        }
    } // namespace

    bool isLowerHex(const std::string& s) {
        for (char c: s) {
            if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f')))) return false;
        }
        return true;
    }

    std::string reverseHex(const std::string& hex) {
        std::string out;
        out.reserve(hex.size());
        for (size_t i = hex.size(); i >= 2; i -= 2) out.append(hex, i - 2, 2);
        return out;
    }

    RawTx parseRawTransaction(const std::string& hex, size_t maxBytes) {
        if (hex.empty() || (hex.size() % 2 != 0)) throw RawTxError("raw transaction must be non-empty even length hex");
        if ((hex.size() / 2) > maxBytes) throw RawTxError("raw transaction exceeds the size limit");
        std::vector<uint8_t> b = fromHex(hex);
        Reader r(b);
        RawTx tx;
        tx.version = static_cast<int32_t>(r.u32());
        size_t afterVersion = r.pos();

        uint64_t nIn = r.compact();
        if (nIn == 0) {
            //segwit marker 0x00 then flag 0x01
            uint8_t flag = r.u8();
            if (flag != 0x01) throw RawTxError("unknown serialization flag");
            tx.hasWitness = true;
            nIn = r.compact();
            if (nIn == 0) throw RawTxError("transaction has no inputs");
        }
        if (nIn > 10000) throw RawTxError("too many inputs");
        for (uint64_t i = 0; i < nIn; i++) {
            RawTxIn in;
            in.prevTxid = reverseHex(toHex(r.need(32), 32));
            in.prevVout = r.u32();
            in.scriptSigHex = r.bytesHex(10000);
            in.sequence = r.u32();
            tx.vin.push_back(in);
        }
        uint64_t nOut = r.compact();
        if (nOut == 0) throw RawTxError("transaction has no outputs");
        if (nOut > 10000) throw RawTxError("too many outputs");
        for (uint64_t i = 0; i < nOut; i++) {
            RawTxOut out;
            out.atoms = r.u64();
            if (out.atoms > 2100000000000000000ULL) throw RawTxError("output value out of range");
            out.scriptPubKeyHex = r.bytesHex(10000);
            tx.vout.push_back(out);
        }
        size_t outEnd = r.pos();
        if (tx.hasWitness) {
            bool anyWitness = false;
            for (RawTxIn& in: tx.vin) {
                uint64_t items = r.compact();
                if (items > 10000) throw RawTxError("too many witness items");
                for (uint64_t k = 0; k < items; k++) in.witness.push_back(r.bytesHex(4000000));
                if (items > 0) anyWitness = true;
            }
            if (!anyWitness) throw RawTxError("witness flag set with no witness data");
        }
        tx.locktime = r.u32();
        if (!r.done()) throw RawTxError("trailing bytes after transaction");

        //txid = double sha256 of the legacy serialization (version | ins | outs | locktime)
        std::vector<uint8_t> legacy(b.begin(), b.begin() + afterVersion);
        //with witness the input count follows the 2 byte marker/flag; everything from there to
        //the end of the outputs is the legacy body verbatim
        size_t bodyStart = tx.hasWitness ? (afterVersion + 2) : afterVersion;
        legacy.insert(legacy.end(), b.begin() + bodyStart, b.begin() + outEnd);
        putU32(legacy, tx.locktime);
        SHA256 h1;
        h1.update(legacy.data(), legacy.size());
        std::array<uint8_t, 32> d1 = h1.digest();
        SHA256 h2;
        h2.update(d1.data(), d1.size());
        std::array<uint8_t, 32> d2 = h2.digest();
        tx.txid = reverseHex(toHex(d2.data(), d2.size()));

        //REV-18: wtxid = double sha256 of the exact bytes (witness included); the txid does not
        //commit to the witness, so only the wtxid identifies the signatures and spending path
        SHA256 w1;
        w1.update(b.data(), b.size());
        std::array<uint8_t, 32> e1 = w1.digest();
        SHA256 w2;
        w2.update(e1.data(), e1.size());
        std::array<uint8_t, 32> e2 = w2.digest();
        tx.wtxid = reverseHex(toHex(e2.data(), e2.size()));
        return tx;
    }

} // namespace DSAsset
