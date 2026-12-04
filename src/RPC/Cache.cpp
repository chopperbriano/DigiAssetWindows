//
// Created by mctrivia on 05/04/24.
//
// RPC::Cache implementation - see Cache.h. Provides the response cache used by
// the node's JSON-RPC server: key generation, thread-safe lookup/insert,
// event-driven invalidation, and size-based eviction.
//

#include "Cache.h"
#include "crypto/SHA256.h"

namespace RPC {

    // Build the cache key by hashing the method name concatenated with the
    // styled-JSON serialization of its params, so identical requests collide
    // to the same 32-byte SHA256 key.
    std::array<uint8_t, 32> Cache::generateKey(const std::string& method, const Json::Value& params) {
        // Convert method and params to a single string
        std::string input = method + params.toStyledString();

        // Initialize SHA256 object and update it with the input
        SHA256 sha256;
        sha256.update(input);

        // Compute the digest
        return sha256.digest();
    }

    // Under lock, find the entry for (method, params); on hit copy the stored
    // Response out and return true, else return false. Does not refresh age.
    bool Cache::isCached(const std::string& method, const Json::Value& params, Response& response) {
        std::array<uint8_t, 32> key = generateKey(method, params);
        std::lock_guard<std::mutex> lock(_cacheMutex);
        auto it = _cacheMap.find(key);
        if (it == _cacheMap.end()) {
            return false;
        }
        response = it->second.response;
        return true;
    }

    // Under lock, insert a new entry or overwrite an existing one and reset its
    // timestamp. New entries add their byte size (plus per-entry overhead) to
    // the running total; overwriting an existing entry adjusts the total by the
    // size DELTA so the cap stays accurate; then removeOldestEntries() enforces it.
    void Cache::addResponse(const std::string& method, const Json::Value& params, const Response& response) {
        // Never store a "never cache" response (blocksGoodFor<0). Eviction relies
        // on newBlockAdded(), which is skipped during bulk sync, so caching a live
        // response here would freeze it stale for the whole initial sync (e.g.
        // getnodestats reporting the same syncHeight forever).
        if (!response.isCacheable()) return;
        std::array<uint8_t, 32> key = generateKey(method, params);
        std::lock_guard<std::mutex> lock(_cacheMutex);
        if (_bulkSync) return; //nothing would ever evict it (see setBulkSync)

        // Check if the entry already exists and update it
        auto it = _cacheMap.find(key);
        if (it != _cacheMap.end()) {
            // Update existing entry - adjust the running total by the size delta.
            // Safe as size_t modular arithmetic: the old entry already contributed
            // its size, so _currentCacheSize >= the old size and cannot underflow.
            unlinkEntry(key, it->second.response);
            _currentCacheSize += response.size() - it->second.response.size();
            it->second.response = response;
            it->second.timestamp = std::chrono::steady_clock::now();
        } else {
            // Add new entry
            _currentCacheSize += response.size() + _entryOverhead;
            _cacheMap.emplace(key, CacheEntry(response));
        }
        linkEntry(key, response);

        // Ensure cache does not exceed max size
        removeOldestEntries();
    }

    // Record the entry under every address that invalidates it. Caller holds _cacheMutex.
    void Cache::linkEntry(const Key& key, const Response& response) {
        for (const std::string& address: response.invalidateOnAddressChange()) {
            _addressIndex[address].insert(key);
        }
    }

    // Undo linkEntry, dropping addresses left with no entries. Caller holds _cacheMutex.
    void Cache::unlinkEntry(const Key& key, const Response& response) {
        for (const std::string& address: response.invalidateOnAddressChange()) {
            auto indexIt = _addressIndex.find(address);
            if (indexIt == _addressIndex.end()) continue;
            indexIt->second.erase(key);
            if (indexIt->second.empty()) _addressIndex.erase(indexIt);
        }
    }

    // The single exit from _cacheMap: unlinks the entry from the address index and
    // reclaims its size. Returns the iterator after it. Caller holds _cacheMutex.
    Cache::CacheMap::iterator Cache::eraseEntry(CacheMap::iterator it) {
        unlinkEntry(it->first, it->second.response);
        _currentCacheSize -= (it->second.response.size() + _entryOverhead);
        return _cacheMap.erase(it);
    }

    // Drop every entry the given address invalidates, found through the address
    // index rather than by asking every cached response. Caller holds _cacheMutex.
    void Cache::addressChangedLocked(const std::string& address) {
        auto indexIt = _addressIndex.find(address);
        if (indexIt == _addressIndex.end()) return;
        //copy: eraseEntry edits this very set (and removes it once empty)
        std::vector<Key> keys(indexIt->second.begin(), indexIt->second.end());
        for (const Key& key: keys) {
            auto it = _cacheMap.find(key);
            if (it != _cacheMap.end()) eraseEntry(it);
        }
        _addressIndex.erase(address); //normally already gone; never leave a stale entry
    }

    // Under lock, drop every cached Response that depends on the given address.
    void Cache::addressChanged(const std::string& address) {
        std::lock_guard<std::mutex> lock(_cacheMutex);
        addressChangedLocked(address);
    }

    // Under one lock, drop every cached Response that depends on any of the addresses.
    void Cache::addressesChanged(const std::vector<std::string>& addresses) {
        if (addresses.empty()) return;
        std::lock_guard<std::mutex> lock(_cacheMutex);
        if (_cacheMap.empty()) return;
        for (const std::string& address: addresses) addressChangedLocked(address);
    }

    // Enter (empty the cache, stop storing) or leave bulk-sync mode. See Cache.h.
    void Cache::setBulkSync(bool bulkSync) {
        std::lock_guard<std::mutex> lock(_cacheMutex);
        if (bulkSync == _bulkSync) return;
        _bulkSync = bulkSync;
        if (bulkSync) {
            _cacheMap.clear();
            _addressIndex.clear();
            _currentCacheSize = 0;
        }
    }

    // Under lock, drop every cached Response that reports it is no longer valid
    // now that a new block has been added (e.g. its blocksGoodFor has elapsed),
    // reclaiming the freed size from the running total.
    void Cache::newBlockAdded() {
        std::lock_guard<std::mutex> lock(_cacheMutex);
        for (auto it = _cacheMap.begin(); it != _cacheMap.end(); ) {
            if (it->second.response.newBlockAdded() > 0) {
                it = eraseEntry(it);
            } else {
                ++it;
            }
        }
    }

    // Under lock, drop every cached Response that reports it is invalidated by
    // a newly issued asset, reclaiming the freed size from the running total.
    void Cache::newAssetIssued() {
        std::lock_guard<std::mutex> lock(_cacheMutex);
        for (auto it = _cacheMap.begin(); it != _cacheMap.end(); ) {
            if (it->second.response.newAssetIssued() > 0) {
                it = eraseEntry(it);
            } else {
                ++it;
            }
        }
    }

    // Evict entries oldest-first (by timestamp) until the running size total is
    // back within _maxCacheSize. Called with the mutex already held. O(n) scan
    // per eviction. Caller must hold _cacheMutex.
    void Cache::removeOldestEntries() {
        while (_currentCacheSize > _maxCacheSize && !_cacheMap.empty()) {
            auto oldest = _cacheMap.begin();
            for (auto it = _cacheMap.begin(); it != _cacheMap.end(); ++it) {
                if (it->second.timestamp < oldest->second.timestamp) {
                    oldest = it;
                }
            }
            eraseEntry(oldest);
        }
    }
}
