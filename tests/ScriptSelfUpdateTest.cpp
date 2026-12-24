//
// ScriptSelfUpdateTest - the node's own updater for the maintenance script (setup-digiasset.ps1).
// Needs nothing running; the signature test is Windows only (CNG).
//
#include "ScriptSelfUpdate.h"
#include "gtest/gtest.h"
#include <string>

namespace {
    //SHA256SUMS and SHA256SUMS.sig exactly as published with v0.3.3-win.161
    const std::string RELEASE_161_SUMS =
        "# release v0.3.3-win.161\n"
        "7c8d161538ac277ffc39396cef71257811178605012bcc5d20fc90060991b1df  DigiAssetPoolServer.exe\n"
        "015727259ca29763908477f3a9a40aeb6071474eb04f0f0ea3ef0926086cf00c  DigiAssetWindows.exe\n"
        "86fced7846787336e19fbd96059b24234d9acd8ea0c2ccf7b32c5ca82c6430b4  DigiAssetWindows-cli.exe\n"
        "1206be341dc38a6842b947e8e813c5f0d8dd9ef7f8342913150e13d6f0bab764  example.cfg\n"
        "7c3a4fa95c998e8ac094530e68452db658a86a52527506a0d6abc4dffe8d7534  memwatch.ps1\n"
        "4232c856563d7358f7aa8479224d4b664d6d740eedf7b57b9e3b17adde16927d  monitor-node.ps1\n"
        "856f158fc28864a465bd150599d11808ac48d9b0c23b7f8e13b60b4a27ab899d  seed-digibyte.ps1\n"
        "cdc87c01d44d11deec59b22d139a556164ee1ccf103a3d689d8011256cc7e73f  setup-digiasset.ps1\n"
        "86aa36885bd58fc0f6e76926b2034651cb544aacd836b389ebaddb61a2d2508e  stop-node.ps1\n"
        "0ef5dd7f267515e6b52c677bb21f4f05c04e9b662854d0b196f4041db1c6e016  update-binaries.ps1\n"
        "4eeaf496fbdb38772a5559826ffe2de21b409a3298f2ddf84a9ab7eeb4262f2f  update-node.ps1\n"
        "c7e96141415fdc16861f28b6a6e5dbe99a01de0d0b98b5ffa5d287f408e42518  web.zip\n";
    const std::string RELEASE_161_SIG = "KiuaUzHOPKxcCY0MvI58RNC2dxlLJ1usUY4JRoo/anacNuF3KMhkzAZlTvEH0DpbY/dYYDgrF7brfvzVy8NF+Prnv3fJDylX2k4sn0P7GLIX13tyNoz6rJZZ7oi+97NsqE2/JrYXOrKje6qs3yCuLY/pFfuVmgC6qSsSRdUGJhrZcagFn5vjiaYPCkmmcNo9kMNzU3oC/wZ5GI9f0xij4gClsyNAg3eyltVvQO7CP2T5OEY7BiGpbPR/D5Fp/AFy1arw7kGBMfKqXKnk755X72nM2j+lXXiGGFmw1rTJCxL+LZLygMRugjeNGufeQ792O2eoWch0wPapmh8C4hCUReCLrQ0OtBQT5MQpxFX3Vd2/qDp8NexrePgRtc6PQ47D/D4UdKy5QRCaSGZLIQgRlHXZbR4DTQnhF1a3ijH906v9Mio693kFR3dbeWx5eC+bhOIxpehQJbJ6f8Pmbwg0PjaSyERW2MLCGHaXdIH8PgCX2zDWf0uknWfJH9JJTRdm";
}

TEST(ScriptSelfUpdate, ReadsTheScriptVersion) {
    EXPECT_EQ(ScriptSelfUpdate::scriptVersion("x\n$SCRIPT_VERSION = '2.51.0'\ny"), "2.51.0");
    EXPECT_EQ(ScriptSelfUpdate::scriptVersion("$SCRIPT_VERSION='2.45.0'"), "2.45.0");
    EXPECT_EQ(ScriptSelfUpdate::scriptVersion("no version here"), "");
}

//Never a downgrade: only a strictly newer release copy replaces the installed one.
TEST(ScriptSelfUpdate, ComparesVersionsAsNumbers) {
    EXPECT_TRUE(ScriptSelfUpdate::isNewer("2.51.0", "2.45.0"));
    EXPECT_TRUE(ScriptSelfUpdate::isNewer("2.100.0", "2.51.0"));
    EXPECT_TRUE(ScriptSelfUpdate::isNewer("2.51.1", "2.51"));
    EXPECT_FALSE(ScriptSelfUpdate::isNewer("2.51.0", "2.51.0"));
    EXPECT_FALSE(ScriptSelfUpdate::isNewer("2.50.0", "2.51.0"));
    EXPECT_TRUE(ScriptSelfUpdate::isNewer("2.51.0", ""));
    EXPECT_FALSE(ScriptSelfUpdate::isNewer("", "2.51.0"));
}

TEST(ScriptSelfUpdate, ReadsTheSignedChecksums) {
    EXPECT_EQ(ScriptSelfUpdate::releaseTag(RELEASE_161_SUMS), "v0.3.3-win.161");
    EXPECT_EQ(ScriptSelfUpdate::listedHash(RELEASE_161_SUMS, "setup-digiasset.ps1").size(), 64u);
    EXPECT_EQ(ScriptSelfUpdate::listedHash(RELEASE_161_SUMS, "not-in-the-release.ps1"), "");
    EXPECT_EQ(ScriptSelfUpdate::releaseTag("abc  file\n"), "");
}

#ifdef _WIN32
//The same check the scripts make (RSA-SHA256 with the release key) - on a real release.
TEST(ScriptSelfUpdate, AcceptsARealReleaseSignatureAndNothingElse) {
    EXPECT_TRUE(ScriptSelfUpdate::verifyReleaseSignature(RELEASE_161_SUMS, RELEASE_161_SIG));
    std::string tampered = RELEASE_161_SUMS;
    tampered[tampered.size() / 2] ^= 1;
    EXPECT_FALSE(ScriptSelfUpdate::verifyReleaseSignature(tampered, RELEASE_161_SIG));
    EXPECT_FALSE(ScriptSelfUpdate::verifyReleaseSignature(RELEASE_161_SUMS, "AAAA"));
    EXPECT_FALSE(ScriptSelfUpdate::verifyReleaseSignature(RELEASE_161_SUMS, ""));
}
#endif

#ifdef _WIN32
#include <filesystem>
#include <fstream>
#include <sstream>

//End to end against the live GitHub release (needs internet, so not part of the normal run):
//  Unit_Tests_run --gtest_also_run_disabled_tests --gtest_filter=ScriptSelfUpdate.DISABLED_*
TEST(ScriptSelfUpdate, DISABLED_UpdatesAStuckScriptFromTheLatestRelease) {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "digiasset-scriptupdate-test";
    fs::create_directories(dir);
    fs::path script = dir / "setup-digiasset.ps1";
    auto write = [&](const std::string& text) { std::ofstream(script, std::ios::binary | std::ios::trunc) << text; };
    auto read = [&]() { std::ifstream in(script, std::ios::binary); std::ostringstream s; s << in.rdbuf(); return s.str(); };

    //a stuck 2.45.0 is replaced by the release's (newer) copy
    write("$SCRIPT_VERSION = '2.45.0'\n");
    ScriptSelfUpdate::checkScript(script.string());
    std::string updated = read();
    EXPECT_TRUE(ScriptSelfUpdate::isNewer(ScriptSelfUpdate::scriptVersion(updated), "2.50.0")) << updated.substr(0, 200);
    EXPECT_NE(updated.find("$ReleasePublicKey"), std::string::npos);
    EXPECT_FALSE(fs::exists(dir / "setup-digiasset.ps1.new"));

    //a newer copy (a canary) is never downgraded
    write("$SCRIPT_VERSION = '99.0.0'\n");
    ScriptSelfUpdate::checkScript(script.string());
    EXPECT_EQ(read(), "$SCRIPT_VERSION = '99.0.0'\n");

    fs::remove_all(dir);
}
#endif
