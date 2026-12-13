// DSAsset/Snapshot.cpp - see Snapshot.h
#include "DSAsset/Snapshot.h"
#include "Blob.h"
#include "DigiAssetRules.h"

namespace DSAsset {

    namespace {
        class Stmt {
            sqlite3_stmt* _s = nullptr;

        public:
            Stmt(sqlite3* db, const char* sql) {
                if (sqlite3_prepare_v2(db, sql, -1, &_s, nullptr) != SQLITE_OK) {
                    throw SnapshotError(std::string("snapshot prepare failed: ") + sqlite3_errmsg(db));
                }
            }
            ~Stmt() { sqlite3_finalize(_s); }
            sqlite3_stmt* get() { return _s; }
            void bindHex(int i, const std::string& hex) {
                Blob b(hex);
                sqlite3_bind_blob(_s, i, b.data(), static_cast<int>(b.length()), SQLITE_TRANSIENT);
            }
            void bindText(int i, const std::string& t) { sqlite3_bind_text(_s, i, t.c_str(), -1, SQLITE_TRANSIENT); }
            void bindInt(int i, int64_t v) { sqlite3_bind_int64(_s, i, v); }
            bool step() {
                int rc = sqlite3_step(_s);
                if (rc == SQLITE_ROW) return true;
                if (rc == SQLITE_DONE) return false;
                throw SnapshotError("snapshot step failed (" + std::to_string(rc) + ")");
            }
            bool isNull(int c) { return sqlite3_column_type(_s, c) == SQLITE_NULL; }
            int64_t i64(int c) { return sqlite3_column_int64(_s, c); }
            //REV-05: a stored quantity, height or index must be a non-negative integer; a
            //negative or non-integer value is corruption, never wrapped into a huge unsigned
            uint64_t u64(int c, const char* what) {
                if (sqlite3_column_type(_s, c) != SQLITE_INTEGER) throw SnapshotError(std::string("non-integer ") + what + " in chain.db");
                int64_t v = sqlite3_column_int64(_s, c);
                if (v < 0) throw SnapshotError(std::string("negative ") + what + " in chain.db (" + std::to_string(v) + ")");
                return static_cast<uint64_t>(v);
            }
            std::string text(int c) {
                const unsigned char* t = sqlite3_column_text(_s, c);
                return t ? reinterpret_cast<const char*>(t) : "";
            }
            std::string blobHex(int c) {
                const void* p = sqlite3_column_blob(_s, c);
                int n = sqlite3_column_bytes(_s, c);
                if ((p == nullptr) || (n == 0)) return "";
                return Blob(p, n).toHex();
            }
            std::vector<uint8_t> blob(int c) {
                const uint8_t* p = static_cast<const uint8_t*>(sqlite3_column_blob(_s, c));
                int n = sqlite3_column_bytes(_s, c);
                if ((p == nullptr) || (n == 0)) return {};
                return std::vector<uint8_t>(p, p + n);
            }
        };

        const char* UTXO_COLUMNS = "SELECT txid, vout, address, aout, assetIndex, amount, heightCreated, heightDestroyed, issuance, spentTXID FROM utxos ";

        Snapshot::UtxoRow readRow(Stmt& s) {
            Snapshot::UtxoRow r;
            r.txid = s.blobHex(0);
            uint64_t vout = s.u64(1, "utxos.vout");
            if (vout > 0xFFFFu) throw SnapshotError("utxos.vout out of range in chain.db");
            r.vout = static_cast<uint32_t>(vout);
            r.address = s.text(2);
            r.hasAout = !s.isNull(3);
            if (r.hasAout) {
                uint64_t aout = s.u64(3, "utxos.aout");
                if (aout > 0xFFFFFFFFu) throw SnapshotError("utxos.aout out of range in chain.db");
                r.aout = static_cast<uint32_t>(aout);
            }
            r.assetIndex = s.u64(4, "utxos.assetIndex");
            r.amount = s.u64(5, "utxos.amount");
            r.heightCreated = s.u64(6, "utxos.heightCreated");
            r.destroyed = !s.isNull(7);
            r.heightDestroyed = r.destroyed ? s.u64(7, "utxos.heightDestroyed") : 0;
            r.issuance = !s.isNull(8) && (s.i64(8) != 0);
            r.spentTxid = s.isNull(9) ? "" : s.blobHex(9);
            return r;
        }
    } // namespace

    Snapshot::Snapshot(const std::string& dbFile) {
        if (sqlite3_open_v2(dbFile.c_str(), &_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
            if (_db) sqlite3_close_v2(_db);
            _db = nullptr;
            throw SnapshotError("could not open a read-only snapshot connection");
        }
        sqlite3_busy_timeout(_db, 5000);
        //query_only is belt and braces on top of SQLITE_OPEN_READONLY
        sqlite3_exec(_db, "PRAGMA query_only = 1;", nullptr, nullptr, nullptr);
        if (sqlite3_exec(_db, "BEGIN DEFERRED;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            sqlite3_close_v2(_db);
            _db = nullptr;
            throw SnapshotError("could not begin the snapshot read transaction");
        }
        _open = true;
        //the first read fixes the WAL snapshot for the whole transaction
        anchor();
    }

    Snapshot::~Snapshot() {
        if (_open) sqlite3_exec(_db, "ROLLBACK;", nullptr, nullptr, nullptr);
        if (_db) sqlite3_close_v2(_db);
    }

    Snapshot::Anchor Snapshot::anchor() {
        Stmt s(_db, "SELECT height, hash, generation, rewinds FROM dsanchor WHERE id=1;");
        Anchor a;
        if (!s.step()) throw SnapshotError("dsanchor row missing");
        a.committed = !s.isNull(0) && !s.isNull(1);
        if (a.committed) {
            a.height = s.u64(0, "dsanchor.height");
            a.hash = s.blobHex(1);
        }
        a.generation = s.u64(2, "dsanchor.generation");
        a.rewinds = s.u64(3, "dsanchor.rewinds");
        return a;
    }

    std::map<std::string, std::string> Snapshot::identity() {
        Stmt s(_db, "SELECT key, value FROM dsidentity;");
        std::map<std::string, std::string> out;
        while (s.step()) out[s.text(0)] = s.text(1);
        return out;
    }

    bool Snapshot::blockHash(uint64_t height, std::string& hashOut) {
        Stmt s(_db, "SELECT hash FROM blocks WHERE height=?;");
        s.bindInt(1, static_cast<int64_t>(height));
        if (!s.step()) return false;
        hashOut = s.blobHex(0);
        return true;
    }

    uint64_t Snapshot::headerHeight() {
        Stmt s(_db, "SELECT MAX(height) FROM blocks;");
        if (!s.step() || s.isNull(0)) return 0;
        return s.u64(0, "blocks.height");
    }

    std::vector<Snapshot::UtxoRow> Snapshot::outpointRows(const std::string& txid, uint32_t vout) {
        Stmt s(_db, (std::string(UTXO_COLUMNS) + "WHERE txid=? AND vout=? ORDER BY aout;").c_str());
        s.bindHex(1, txid);
        s.bindInt(2, vout);
        std::vector<UtxoRow> out;
        while (s.step()) out.push_back(readRow(s));
        return out;
    }

    std::vector<Snapshot::UtxoRow> Snapshot::rowsCreatedBy(const std::string& txid) {
        Stmt s(_db, (std::string(UTXO_COLUMNS) + "WHERE txid=? ORDER BY vout, aout;").c_str());
        s.bindHex(1, txid);
        std::vector<UtxoRow> out;
        while (s.step()) out.push_back(readRow(s));
        return out;
    }

    std::vector<Snapshot::UtxoRow> Snapshot::rowsSpentBy(const std::string& txid) {
        Stmt s(_db, (std::string(UTXO_COLUMNS) + "WHERE spentTXID=? ORDER BY txid, vout, aout;").c_str());
        s.bindHex(1, txid);
        std::vector<UtxoRow> out;
        while (s.step()) out.push_back(readRow(s));
        return out;
    }

    bool Snapshot::asset(uint64_t assetIndex, AssetRow& out) {
        Stmt s(_db, "SELECT assetIndex, assetId, cid, issueAddress, rules, heightCreated, heightUpdated, expires FROM assets WHERE assetIndex=?;");
        s.bindInt(1, static_cast<int64_t>(assetIndex));
        if (!s.step()) return false;
        out.assetIndex = s.u64(0, "assets.assetIndex");
        out.assetId = s.text(1);
        out.cid = s.text(2);
        out.issueAddress = s.text(3);
        out.rules = s.blob(4);
        out.heightCreated = s.u64(5, "assets.heightCreated");
        out.heightUpdated = s.u64(6, "assets.heightUpdated");
        //Database binds DigiAssetRules::getExpiry() as int64, so EXPIRE_NEVER (UINT64_MAX) is stored
        //as -1; NULL is the DigiByte row.  Anything else is a real expiry.
        out.hasExpires = !s.isNull(7) &&
                         (static_cast<uint64_t>(s.i64(7)) != DigiAssetRules::EXPIRE_NEVER);
        return true;
    }

    std::vector<uint64_t> Snapshot::assetIndexesForId(const std::string& assetId) {
        Stmt s(_db, "SELECT assetIndex FROM assets WHERE assetId=? ORDER BY assetIndex;");
        s.bindText(1, assetId);
        std::vector<uint64_t> out;
        while (s.step()) out.push_back(s.u64(0, "assets.assetIndex"));
        return out;
    }

    std::vector<std::string> Snapshot::issuanceTxids(uint64_t assetIndex) {
        Stmt s(_db, "SELECT DISTINCT txid FROM utxos WHERE assetIndex=? AND issuance=1;");
        s.bindInt(1, static_cast<int64_t>(assetIndex));
        std::vector<std::string> out;
        while (s.step()) out.push_back(s.blobHex(0));
        return out;
    }

    bool Snapshot::digiDollarOutpoint(const std::string& txid, uint32_t vout) {
        Stmt a(_db, "SELECT 1 FROM ddutxos WHERE txid=? AND vout=? LIMIT 1;");
        a.bindHex(1, txid);
        a.bindInt(2, vout);
        if (a.step()) return true;
        Stmt b(_db, "SELECT 1 FROM ddvaults WHERE txid=? AND vout=? LIMIT 1;");
        b.bindHex(1, txid);
        b.bindInt(2, vout);
        return b.step();
    }

    int64_t Snapshot::flagInt(const std::string& key, int64_t defaultValue) {
        Stmt s(_db, "SELECT value FROM flags WHERE key=?;");
        s.bindText(1, key);
        if (!s.step() || s.isNull(0)) return defaultValue;
        return s.i64(0);
    }

    bool Snapshot::prunedBelow(uint64_t& height) {
        Stmt s(_db, "SELECT value FROM flags WHERE key='wasPrunedUTXOHistory';");
        height = 0;
        if (!s.step() || s.isNull(0)) return false; //never pruned
        int64_t v = s.i64(0);
        if (v <= 0) return false;                   //-1: never pruned
        height = static_cast<uint64_t>(v);
        return true;
    }

    bool Snapshot::isWatchAddress(const std::string& address) {
        Stmt s(_db, "SELECT 1 FROM exchangeWatch WHERE address=? LIMIT 1;");
        s.bindText(1, address);
        return s.step();
    }

} // namespace DSAsset
