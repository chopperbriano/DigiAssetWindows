// DSAsset/NetworkProfile.cpp - see NetworkProfile.h
#include "DSAsset/NetworkProfile.h"
#include <atomic>
#include <mutex>

namespace DSAsset {

    namespace {
        std::mutex profileMutex;
        NetworkProfile profile;
        std::atomic<unsigned int> startHeight{MAINNET_ASSET_START_HEIGHT};
    } // namespace

    NetworkProfile resolveProfile(const std::string& coreChain, const std::string& genesis) {
        NetworkProfile p;
        p.coreChain = coreChain;
        p.genesis = genesis;
        if ((coreChain == "main") && (genesis == MAINNET_GENESIS)) {
            p.name = "mainnet";
            p.assetStartHeight = MAINNET_ASSET_START_HEIGHT;
            p.apiSupported = false; //Phase 02: production use is not authorised
        } else if ((coreChain == "regtest") && (genesis == REGTEST_GENESIS)) {
            p.name = "regtest";
            p.assetStartHeight = 0;
            p.apiSupported = true;
        } else {
            p.name = "unsupported";
            p.assetStartHeight = MAINNET_ASSET_START_HEIGHT;
            p.apiSupported = false;
        }
        return p;
    }

    void setActiveProfile(const NetworkProfile& newProfile) {
        std::lock_guard<std::mutex> lock(profileMutex);
        profile = newProfile;
        startHeight = newProfile.assetStartHeight;
    }

    NetworkProfile activeProfile() {
        std::lock_guard<std::mutex> lock(profileMutex);
        return profile;
    }

    unsigned int activeAssetStartHeight() {
        return startHeight;
    }

} // namespace DSAsset
