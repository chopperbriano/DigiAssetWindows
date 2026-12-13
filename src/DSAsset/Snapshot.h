// DSAsset/Snapshot.h - read-only, transaction-stable view of chain.db (DSIP-0001).
//
// Opens its OWN read-only SQLite connection and holds one read transaction for its lifetime,
// so every query sees the same committed WAL snapshot: never a write in progress on the
// indexer's connection, never the header of a block whose transactions are not committed.
// It never uses Database (whose getAssetUTXO mutates an in-memory cache) and cannot write.
#ifndef DIGIASSET_CORE_DSASSET_SNAPSHOT_H
#define DIGIASSET_CORE_DSASSET_SNAPSHOT_H

#include "sqlite3.h"
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace DSAsset {

    class SnapshotError : public std::runtime_error {
    public:
        explicit SnapshotError(const std::string& m) : std::runtime_error(m) {}
    };

    class Snapshot {
        sqlite3* _db = nullptr;
        bool _open = false;

    public:
        struct Anchor {
            bool committed = false; //false: nothing committed yet (height/hash empty)
            uint64_t height = 0;
            std::string hash;
            uint64_t generation = 0;
            uint64_t rewinds = 0;
        };
        struct UtxoRow {
            std::string txid;
            uint32_t vout = 0;
            std::string address;
            bool hasAout = false;
            uint32_t aout = 0;
            uint64_t assetIndex = 0;
            uint64_t amount = 0;
            uint64_t heightCreated = 0;
            bool destroyed = false;
            uint64_t heightDestroyed = 0;
            bool issuance = false;
            std::string spentTxid;
        };
        struct AssetRow {
            uint64_t assetIndex = 0;
            std::string assetId;
            std::string cid;
            std::string issueAddress;
            std::vector<uint8_t> rules;
            uint64_t heightCreated = 0;
            uint64_t heightUpdated = 0;
            bool hasExpires = false;
        };

        explicit Snapshot(const std::string& dbFile);
        ~Snapshot();
        Snapshot(const Snapshot&) = delete;
        Snapshot& operator=(const Snapshot&) = delete;

        Anchor anchor();
        std::map<std::string, std::string> identity();
        bool blockHash(uint64_t height, std::string& hashOut);
        uint64_t headerHeight(); //newest header row; may name a block still being processed
        std::vector<UtxoRow> outpointRows(const std::string& txid, uint32_t vout);
        std::vector<UtxoRow> rowsCreatedBy(const std::string& txid);
        std::vector<UtxoRow> rowsSpentBy(const std::string& txid);
        bool asset(uint64_t assetIndex, AssetRow& out);
        std::vector<uint64_t> assetIndexesForId(const std::string& assetId);
        std::vector<std::string> issuanceTxids(uint64_t assetIndex);
        bool digiDollarOutpoint(const std::string& txid, uint32_t vout);
        bool isWatchAddress(const std::string& address);
        //REV-06: true (with the height) if the indexer pruned spent outputs and block rows
        //below that height (flags.wasPrunedUTXOHistory); false if it never pruned
        bool prunedBelow(uint64_t& height);
        //Phase 03.1: a flags row (wasPruned*History, dsassetFullHistory); defaultValue when absent
        int64_t flagInt(const std::string& key, int64_t defaultValue);
    };

} // namespace DSAsset

#endif
