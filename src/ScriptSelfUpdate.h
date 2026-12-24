//
// ScriptSelfUpdate - keeps the maintenance script (setup-digiasset.ps1 beside the exe) current from the node itself.
//
// The maintenance task updates that script on its own, but only while the script's own updater works: setup
// 2.39-2.47 overwrote its temp-folder variable ($tmp is $Tmp in PowerShell), so its self-update failed on every
// run and those nodes never got a fix again - although the node exe kept updating. This is a second, independent
// path: a few minutes after start and then every 6 hours the node downloads the latest release's SHA256SUMS and
// SHA256SUMS.sig, checks the signature against the release key (the same key the scripts carry;
// tools\release-key.ps1 -CheckKeys keeps them equal), downloads setup-digiasset.ps1 from that same release, checks
// its hash, and replaces the installed copy only when the release's is a NEWER version.  Windows only; a no-op
// where there is no setup-digiasset.ps1 beside the exe (a node not installed by setup).
//
#ifndef DIGIASSET_CORE_SCRIPTSELFUPDATE_H
#define DIGIASSET_CORE_SCRIPTSELFUPDATE_H

#include <string>

namespace ScriptSelfUpdate {
    /** Starts the background check (Windows only). */
    void start();

    /** Stops it and waits for it (shutdown). */
    void stop();

    /** One check of the script at scriptPath, now (what the background check does; used by the network test). */
    void checkScript(const std::string& scriptPath);

    /**
     * For the dashboard: empty while the maintenance script is fine, otherwise one short line, e.g.
     * "setup 2.45.0 is too old to update itself - see the log".
     */
    std::string warning();

    /** "x.y.z" from a script's  $SCRIPT_VERSION = 'x.y.z'  line, "" if there is none (exposed for the unit test). */
    std::string scriptVersion(const std::string& scriptText);

    /** true if version a is newer than b, comparing dotted numbers ("2.51.0" > "2.45.0"); "" is oldest. */
    bool isNewer(const std::string& a, const std::string& b);

    /** The hash listed for fileName in a sha256sum-format text, lower case; "" if not listed. */
    std::string listedHash(const std::string& sha256sums, const std::string& fileName);

    /** The tag on the "# release <tag>" first line, "" if there is none. */
    std::string releaseTag(const std::string& sha256sums);

    /** RSA-SHA256 (PKCS#1 v1.5) check of data against a base64 signature with the release key. Windows only. */
    bool verifyReleaseSignature(const std::string& data, const std::string& signatureBase64);
} // namespace ScriptSelfUpdate

#endif //DIGIASSET_CORE_SCRIPTSELFUPDATE_H
