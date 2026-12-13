// DSAsset/NetworkProfile.h - genesis-bound network profiles for the DigiScript asset API
// (DSIP-0001).  A profile is resolved from what the connected DigiByte Core reports
// (getblockchaininfo.chain and getblockhash 0), never from configuration alone.
//
// The profile decides one indexing parameter: the first height whose transactions are asset
// processed.  Mainnet keeps the historical 8432316 exactly; regtest starts at 0 so a fresh
// regtest chain is indexed.  Every chain that is not positively identified keeps the
// historical value, so behaviour outside regtest is unchanged.
#ifndef DIGIASSET_CORE_DSASSET_NETWORKPROFILE_H
#define DIGIASSET_CORE_DSASSET_NETWORKPROFILE_H

#include <string>

namespace DSAsset {

    constexpr const char* MAINNET_GENESIS = "7497ea1b465eb39f1c8f507bc877078fe016d6fcb6dfad3a64c98dcc6e1e8496";
    constexpr const char* REGTEST_GENESIS = "4598a0f2b823aaf9e77ee6d5e46f1edb824191dcd48b08437b7cec17e6ae6e26";
    constexpr unsigned int MAINNET_ASSET_START_HEIGHT = 8432316; //historical, ChainAnalyzer.cpp pre-DSIP-0001

    struct NetworkProfile {
        std::string name = "unresolved";   //mainnet | regtest | unsupported | unresolved
        std::string coreChain;              //as reported by getblockchaininfo
        std::string genesis;                //as reported by getblockhash 0
        unsigned int assetStartHeight = MAINNET_ASSET_START_HEIGHT;
        bool apiSupported = false;          //the dsasset_* listener may only run when true
    };

    //pure: maps Core's answers to a profile.  Unknown or inconsistent pairs are "unsupported"
    //and keep the historical start height.
    NetworkProfile resolveProfile(const std::string& coreChain, const std::string& genesis);

    //process wide active profile (defaults to "unresolved", which behaves historically)
    void setActiveProfile(const NetworkProfile& profile);
    NetworkProfile activeProfile();
    unsigned int activeAssetStartHeight();

} // namespace DSAsset

#endif
