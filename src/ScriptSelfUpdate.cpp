//
// ScriptSelfUpdate.cpp - see ScriptSelfUpdate.h.
//
#include "ScriptSelfUpdate.h"
#include "Log.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

namespace ScriptSelfUpdate {
    //The release key, exactly as $ReleasePublicKey in setup-digiasset.ps1, node\update-binaries.ps1 and
    //node\update-node.ps1.  tools\release-key.ps1 -CheckKeys fails a release when this copy differs.
    static const char* const RELEASE_PUBLIC_KEY = "<RSAKeyValue><Modulus>s/xQsmSkcWTLaVt7oz71hZYUeNQNEGw83gMh502QSS9ULT8wU7sNTfj32Bb4KaWZTrjg2Mz4lTUbexeV/3/A7OX/MRRrSHbOksP0uvdMgfMZUveTG+pFc9PTOvMEvT4OUOYX+Et4GDlYhoZL6Xo/bI4I9fb8Hssi/AIE/ifzmzq1Wjob/+Q/8/940ehZo5MYY35Q9MNiHyTogprjlVo2uMIYH8h3ZJFLXpJArM58NRGxTwS/HeAA62nQGxeXd+Z+3pyJeZDZy08IrrOcJxrIKgFY+/vdeJF4DtZg+roEz2k8jxBQG9IuN25lQN68rz66qmzIlfhCeO1DodVprgFQKg5VoZ7O6JnzjHb1Zz/z7w+3uh/JltSBUoWL10rLAigT92Wyg5U/7ZYQzoaypWkIm65au4MeDhj0bl3TfLIuX+vb3Q5VQ82WJHkc416BpjzpqSxm1EmGaDj6NyAm9hmY83xs+poRtBP6TgF9XreDXPfTWiD9xsYbyWJgC6Qsm4+F</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>";

    static const char* const RELEASES = "https://github.com/chopperbriano/DigiAssetWindows/releases/";

    //the first setup whose own self-update works (2.39.0-2.47.0 overwrote $Tmp and never updated again)
    static const char* const FIRST_WORKING_SETUP = "2.50.0";

    std::string scriptVersion(const std::string& scriptText) {
        static const std::regex versionLine(R"(\$SCRIPT_VERSION\s*=\s*'([0-9]+(\.[0-9]+)*)')");
        std::smatch m;
        if (std::regex_search(scriptText, m, versionLine)) return m[1].str();
        return "";
    }

    bool isNewer(const std::string& a, const std::string& b) {
        if (a.empty()) return false;
        if (b.empty()) return true;
        auto parts = [](const std::string& v) {
            std::vector<unsigned long> out;
            std::stringstream ss(v);
            std::string piece;
            while (std::getline(ss, piece, '.')) {
                try {
                    out.push_back(std::stoul(piece));
                } catch (...) {
                    out.push_back(0);
                }
            }
            return out;
        };
        std::vector<unsigned long> pa = parts(a), pb = parts(b);
        size_t n = std::max(pa.size(), pb.size());
        for (size_t i = 0; i < n; i++) {
            unsigned long x = (i < pa.size()) ? pa[i] : 0;
            unsigned long y = (i < pb.size()) ? pb[i] : 0;
            if (x != y) return x > y;
        }
        return false;
    }

    std::string listedHash(const std::string& sha256sums, const std::string& fileName) {
        //"<64 hex>  <filename>" - the sha256sum format, one or two spaces, optional '*'
        static const std::regex line(R"(^\s*([0-9a-fA-F]{64})\s+\*?(\S.*?)\s*$)");
        std::stringstream ss(sha256sums);
        std::string text;
        while (std::getline(ss, text)) {
            if (!text.empty() && text.back() == '\r') text.pop_back();
            std::smatch m;
            if (std::regex_match(text, m, line) && (m[2].str() == fileName)) {
                std::string hash = m[1].str();
                for (char& c: hash) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                return hash;
            }
        }
        return "";
    }

    std::string releaseTag(const std::string& sha256sums) {
        static const std::regex first(R"(^#\s*release\s+(v[0-9A-Za-z.\-]+)\s*$)");
        std::string text = sha256sums.substr(0, sha256sums.find('\n'));
        if (!text.empty() && text.back() == '\r') text.pop_back();
        std::smatch m;
        if (std::regex_match(text, m, first)) return m[1].str();
        return "";
    }

    namespace {
        std::mutex stateMutex;
        std::condition_variable wake;
        bool stopping = false;
        std::thread worker;
        std::mutex warningMutex;
        std::string currentWarning;

        void setWarning(const std::string& text) {
            std::lock_guard<std::mutex> lock(warningMutex);
            currentWarning = text;
        }

        std::vector<uint8_t> base64Decode(const std::string& in) {
            static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::vector<uint8_t> out;
            uint32_t buffer = 0;
            int bits = 0;
            for (char c: in) {
                if (c == '=') break;
                size_t v = chars.find(c);
                if (v == std::string::npos) {
                    if (isspace(static_cast<unsigned char>(c))) continue;
                    return {}; //not base64
                }
                buffer = (buffer << 6) | static_cast<uint32_t>(v);
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
                }
            }
            return out;
        }

        std::string xmlField(const std::string& xml, const std::string& tag) {
            size_t a = xml.find("<" + tag + ">");
            size_t b = xml.find("</" + tag + ">");
            if ((a == std::string::npos) || (b == std::string::npos) || (b < a)) return "";
            a += tag.size() + 2;
            return xml.substr(a, b - a);
        }

#ifdef _WIN32
        std::vector<uint8_t> sha256(const std::string& data) {
            std::vector<uint8_t> out;
            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return out;
            if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
                if (BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                                  static_cast<ULONG>(data.size()), 0))) {
                    out.resize(32);
                    if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, out.data(), 32, 0))) out.clear();
                }
                BCryptDestroyHash(hash);
            }
            BCryptCloseAlgorithmProvider(alg, 0);
            return out;
        }

        std::string toHex(const std::vector<uint8_t>& bytes) {
            static const char* digits = "0123456789abcdef";
            std::string out;
            for (uint8_t b: bytes) {
                out += digits[b >> 4];
                out += digits[b & 15];
            }
            return out;
        }

        //HTTPS GET that follows redirects (GitHub release downloads always redirect) but never to plain http.
        bool httpsGet(const std::string& url, size_t maxBytes, std::string& body, std::string& error) {
            body.clear();
            std::wstring wurl(url.begin(), url.end());
            wchar_t host[256] = {0};
            wchar_t path[2048] = {0};
            URL_COMPONENTS parts{};
            parts.dwStructSize = sizeof(parts);
            parts.lpszHostName = host;
            parts.dwHostNameLength = 256;
            parts.lpszUrlPath = path;
            parts.dwUrlPathLength = 2048;
            if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts) || (parts.nScheme != INTERNET_SCHEME_HTTPS)) {
                error = "not an https address";
                return false;
            }
            HINTERNET session = WinHttpOpen(L"DigiAssetWindows-script-update", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            HINTERNET connection = nullptr;
            HINTERNET request = nullptr;
            bool ok = false;
            if (session) {
                WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
                connection = WinHttpConnect(session, host, parts.nPort, 0);
            }
            if (connection) {
                request = WinHttpOpenRequest(connection, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
            }
            if (request) {
                //WinHTTP's default redirect policy already refuses https -> http; set it anyway
                DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
                WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
                if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(request, nullptr)) {
                    DWORD status = 0;
                    DWORD size = sizeof(status);
                    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
                    if (status != 200) {
                        error = "HTTP " + std::to_string(status);
                    } else {
                        ok = true;
                        for (;;) {
                            DWORD available = 0;
                            if (!WinHttpQueryDataAvailable(request, &available)) {
                                ok = false;
                                error = "download interrupted";
                                break;
                            }
                            if (available == 0) break;
                            if (body.size() + available > maxBytes) {
                                ok = false;
                                error = "download larger than expected";
                                break;
                            }
                            std::vector<char> chunk(available);
                            DWORD read = 0;
                            if (!WinHttpReadData(request, chunk.data(), available, &read)) {
                                ok = false;
                                error = "download interrupted";
                                break;
                            }
                            body.append(chunk.data(), read);
                        }
                    }
                } else {
                    error = "no connection (error " + std::to_string(GetLastError()) + ")";
                }
            } else if (error.empty()) {
                error = "no connection (error " + std::to_string(GetLastError()) + ")";
            }
            if (request) WinHttpCloseHandle(request);
            if (connection) WinHttpCloseHandle(connection);
            if (session) WinHttpCloseHandle(session);
            return ok;
        }

        std::string exeDirectory() {
            wchar_t buffer[MAX_PATH] = {0};
            DWORD n = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
            std::wstring full(buffer, n);
            size_t slash = full.find_last_of(L"\\/");
            std::wstring dir = (slash == std::wstring::npos) ? L"." : full.substr(0, slash);
            int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string out(len > 0 ? len - 1 : 0, '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, &out[0], len, nullptr, nullptr);
            return out;
        }

        std::wstring widen(const std::string& utf8) {
            int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
            std::wstring out(len > 0 ? len - 1 : 0, L'\0');
            if (len > 1) MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &out[0], len);
            return out;
        }

        bool readFile(const std::string& path, std::string& out) {
            std::ifstream in(widen(path), std::ios::binary);
            if (!in) return false;
            std::ostringstream ss;
            ss << in.rdbuf();
            out = ss.str();
            return true;
        }

        void checkOnce(const std::string& scriptPath) {
            Log* log = Log::GetInstance();
            std::string installed;
            if (!readFile(scriptPath, installed)) { //not installed by setup: nothing to keep current
                setWarning("");
                return;
            }
            const std::string have = scriptVersion(installed);
            const bool knownStuck = isNewer(FIRST_WORKING_SETUP, have);
            auto fail = [&](const std::string& why) {
                log->addMessage("Maintenance script check: " + why + " (setup " + (have.empty() ? "?" : have) +
                                        " stays; tried again in 6 hours)",
                                Log::WARNING);
                if (knownStuck) setWarning("setup " + have + " can't update itself and the node couldn't either - see the log");
            };

            std::string sums, signature, error;
            const std::string latest = std::string(RELEASES) + "latest/download/";
            if (!httpsGet(latest + "SHA256SUMS", 1 << 20, sums, error) ||
                !httpsGet(latest + "SHA256SUMS.sig", 64 * 1024, signature, error)) {
                return fail("could not download the release checksums: " + error);
            }
            //a release promoted between the two downloads also lands here; the next try gets a matching pair
            if (!verifyReleaseSignature(sums, signature)) return fail("the latest release's checksums are not signed by the release key");
            const std::string tag = releaseTag(sums);
            const std::string want = listedHash(sums, "setup-digiasset.ps1");
            if (tag.empty() || want.empty()) return fail("the latest release lists no setup-digiasset.ps1");

            std::string script;
            if (!httpsGet(std::string(RELEASES) + "download/" + tag + "/setup-digiasset.ps1", 8 << 20, script, error)) {
                return fail("could not download setup-digiasset.ps1 of " + tag + ": " + error);
            }
            if (toHex(sha256(script)) != want) return fail("setup-digiasset.ps1 of " + tag + " does not match its signed checksum");
            const std::string theirs = scriptVersion(script);
            if (!isNewer(theirs, have)) { //current already (or a newer canary copy, which stays)
                setWarning("");
                return;
            }

            const std::string staged = scriptPath + ".new";
            {
                std::ofstream out(widen(staged), std::ios::binary | std::ios::trunc);
                out.write(script.data(), static_cast<std::streamsize>(script.size()));
                if (!out) return fail("could not write " + staged);
            }
            if (!MoveFileExW(widen(staged).c_str(), widen(scriptPath).c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                DeleteFileW(widen(staged).c_str());
                return fail("could not replace " + scriptPath + " (error " + std::to_string(GetLastError()) + ")");
            }
            log->addMessage("Maintenance script updated from setup " + (have.empty() ? "?" : have) + " to " + theirs +
                                    " (" + tag + ", signature and checksum verified). The next maintenance run uses it.",
                            Log::INFO);
            setWarning("");
        }
#endif
    } // namespace

    bool verifyReleaseSignature(const std::string& data, const std::string& signatureBase64) {
#ifdef _WIN32
        const std::string key = RELEASE_PUBLIC_KEY;
        std::vector<uint8_t> modulus = base64Decode(xmlField(key, "Modulus"));
        std::vector<uint8_t> exponent = base64Decode(xmlField(key, "Exponent"));
        std::vector<uint8_t> signature = base64Decode(signatureBase64);
        if (modulus.empty() || exponent.empty() || signature.empty()) return false;

        //BCRYPT_RSAKEY_BLOB header, then the public exponent and the modulus, both big-endian as in the XML
        std::vector<uint8_t> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exponent.size() + modulus.size());
        BCRYPT_RSAKEY_BLOB header{};
        header.Magic = BCRYPT_RSAPUBLIC_MAGIC;
        header.BitLength = static_cast<ULONG>(modulus.size() * 8);
        header.cbPublicExp = static_cast<ULONG>(exponent.size());
        header.cbModulus = static_cast<ULONG>(modulus.size());
        memcpy(blob.data(), &header, sizeof(header));
        memcpy(blob.data() + sizeof(header), exponent.data(), exponent.size());
        memcpy(blob.data() + sizeof(header) + exponent.size(), modulus.data(), modulus.size());

        std::vector<uint8_t> hash = sha256(data);
        if (hash.empty()) return false;
        bool ok = false;
        BCRYPT_ALG_HANDLE rsa = nullptr;
        BCRYPT_KEY_HANDLE handle = nullptr;
        if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&rsa, BCRYPT_RSA_ALGORITHM, nullptr, 0))) {
            if (BCRYPT_SUCCESS(BCryptImportKeyPair(rsa, nullptr, BCRYPT_RSAPUBLIC_BLOB, &handle, blob.data(),
                                                   static_cast<ULONG>(blob.size()), 0))) {
                BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
                ok = BCRYPT_SUCCESS(BCryptVerifySignature(handle, &padding, hash.data(), static_cast<ULONG>(hash.size()),
                                                          signature.data(), static_cast<ULONG>(signature.size()),
                                                          BCRYPT_PAD_PKCS1));
                BCryptDestroyKey(handle);
            }
            BCryptCloseAlgorithmProvider(rsa, 0);
        }
        return ok;
#else
        (void) data;
        (void) signatureBase64;
        (void) xmlField;
        (void) base64Decode;
        return false;
#endif
    }

    void checkScript(const std::string& scriptPath) {
#ifdef _WIN32
        checkOnce(scriptPath);
#else
        (void) scriptPath;
#endif
    }

    void start() {
#ifdef _WIN32
        std::lock_guard<std::mutex> lock(stateMutex);
        if (worker.joinable()) return;
        stopping = false;
        worker = std::thread([]() {
            //false once stop() was called
            auto waitFor = [](std::chrono::minutes delay) {
                std::unique_lock<std::mutex> lock(stateMutex);
                return !wake.wait_for(lock, delay, []() { return stopping; });
            };
            if (!waitFor(std::chrono::minutes(3))) return; //let the node finish starting first
            do {
                try {
                    checkOnce(exeDirectory() + "\\setup-digiasset.ps1");
                } catch (const std::exception& e) {
                    Log::GetInstance()->addMessage(std::string("Maintenance script check failed: ") + e.what(), Log::WARNING);
                } catch (...) {}
            } while (waitFor(std::chrono::minutes(6 * 60)));
        });
#endif
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            stopping = true;
        }
        wake.notify_all();
        if (worker.joinable()) worker.join();
    }

    std::string warning() {
        std::lock_guard<std::mutex> lock(warningMutex);
        return currentWarning;
    }
} // namespace ScriptSelfUpdate
