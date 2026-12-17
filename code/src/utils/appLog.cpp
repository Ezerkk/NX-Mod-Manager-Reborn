/**
 * appLog - Persistent session diagnostics logger & SD log bundle exporter (GPL-2.0)
 *
 * Clean-room implementation using POSIX/stdio only, zero C++ exceptions,
 * strict mutex safety, and immediate fflush() so crash traces survive exit faults.
 */

#include "utils/appLog.hpp"
#include "common/config.hpp"
#include "core/device.hpp"
#include "store/storeProviderRegistry.hpp"
#include "store/tidMap.hpp"
#include "utils/cheatSanitizer.hpp"
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/gameNacp.hpp"
#include "utils/saltyNx.hpp"

#include <algorithm>
#include <borealis/core/logger.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <switch.h>
#include <sys/stat.h>
#include <vector>

namespace appLog {

namespace {

constexpr size_t MAX_SESSION_LOG_BYTES = 2 * 1024 * 1024; // 2 MB cap per session
constexpr int MAX_CRASH_REPORTS_TO_COPY = 3;   // newest reports of this app
constexpr int MAX_GAME_CRASH_REPORTS_TO_COPY = 3; // newest reports of games / other programs
constexpr int MAX_ERPT_REPORTS_TO_COPY = 5;
constexpr size_t TAIL_LINES_IN_REPORT = 120;

std::mutex g_logMutex;
std::FILE* g_logFile = nullptr;
size_t g_bytesWritten = 0;
bool g_truncatedNoticeWritten = false;
bool g_brlsAttached = false;
brls::Event<brls::Logger::TimePoint, brls::LogLevel, std::string>::Subscription g_brlsSub;

std::string formatTimestampNow() {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    if (ms < 0) ms += 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmBuf{};
    localtime_r(&tt, &tmBuf);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
                  tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec, static_cast<int>(ms));
    return std::string(buf);
}

std::string formatHosVersion() {
    u32 ver = hosversionGet();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u",
                  HOSVER_MAJOR(ver), HOSVER_MINOR(ver), HOSVER_MICRO(ver));
    return std::string(buf);
}

/** @brief Atmosphere version from the Exosphere API config item (65000), or "unknown" when spl is unavailable */
std::string formatAmsVersion() {
    std::string out = "unknown";
    if (R_FAILED(splInitialize())) return out;
    u64 v = 0;
    if (R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65000), &v))) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%u.%u.%u", static_cast<unsigned>((v >> 56) & 0xFF),
                      static_cast<unsigned>((v >> 48) & 0xFF), static_cast<unsigned>((v >> 40) & 0xFF));
        out = buf;
    }
    splExit();
    return out;
}

const char* appletModeLabel() {
    AppletType at = appletGetAppletType();
    if (at == AppletType_Application || at == AppletType_SystemApplication) {
        return "Full-RAM (Title Takeover)";
    }
    return "Applet Mode (Album / Reduced RAM)";
}

void writeLineLocked(const char* level, const char* tag, const std::string& message) {
    if (!g_logFile) return;

    if (g_bytesWritten >= MAX_SESSION_LOG_BYTES) {
        if (!g_truncatedNoticeWritten) {
            static const char kTrunc[] = "[LOG CAP REACHED: 2 MB]\n";
            std::fwrite(kTrunc, 1, sizeof(kTrunc) - 1, g_logFile);
            std::fflush(g_logFile);
            g_truncatedNoticeWritten = true;
        }
        return;
    }

    std::string ts = formatTimestampNow();
    std::string line;
    line.reserve(ts.size() + message.size() + 32);
    line += '[';
    line += ts;
    line += "] [";
    line += (level ? level : "INFO");
    line += "] [";
    line += (tag ? tag : "App");
    line += "] ";
    for (char c : message) {
        if (c == '\r') continue;
        line.push_back(c == '\n' ? ' ' : c);
    }
    line.push_back('\n');

    size_t written = std::fwrite(line.data(), 1, line.size(), g_logFile);
    g_bytesWritten += written;
    std::fflush(g_logFile);
}

bool copyFileStream(const std::string& srcPath, const std::string& dstPath) {
    std::FILE* in = std::fopen(srcPath.c_str(), "rb");
    if (!in) return false;

    std::FILE* out = std::fopen(dstPath.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }

    char buf[16 * 1024];
    bool ok = true;
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), in);
        if (n > 0) {
            if (std::fwrite(buf, 1, n, out) != n) {
                ok = false;
                break;
            }
        }
        if (n < sizeof(buf)) {
            if (std::ferror(in)) ok = false;
            break;
        }
    }

    std::fflush(out);
    std::fclose(out);
    std::fclose(in);
    if (!ok) std::remove(dstPath.c_str());
    return ok;
}

std::string readTailLines(const std::string& path, size_t maxLines) {
    auto bytes = fs::readFile(path);
    if (bytes.empty()) return "(file empty or not found)\n";

    std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::vector<size_t> lineStarts;
    lineStarts.push_back(0);
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && i + 1 < text.size()) {
            lineStarts.push_back(i + 1);
        }
    }
    size_t startIdx = lineStarts.size() > maxLines ? lineStarts[lineStarts.size() - maxLines] : 0;
    return text.substr(startIdx);
}

bool startsWithIgnoreCase(const std::string& s, const char* prefix) {
    size_t plen = std::strlen(prefix);
    if (s.size() < plen) return false;
    for (size_t i = 0; i < plen; ++i) {
        char a = s[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool endsWithIgnoreCase(const std::string& s, const char* suffix) {
    size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    size_t off = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        char a = s[off + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

struct CrashReportMeta {
    std::string result;
    std::string programId;
    std::string exceptionType;
    std::string moduleName;
    bool isThisApp = false;
};

struct CrashReportEntry {
    std::string name;
    std::string fullPath;
    time_t mtime = 0;
    CrashReportMeta meta;
};

std::string formatTimeT(time_t tt) {
    if (tt <= 0) return "unknown-date";
    std::tm tmBuf{};
    localtime_r(&tt, &tmBuf);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
                  tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
    return std::string(buf);
}

std::string extractFieldAfter(const char* buf, const char* key) {
    const char* p = std::strstr(buf, key);
    if (!p) return "";
    p += std::strlen(key);
    while (*p == ' ' || *p == '\t') ++p;
    const char* end = p;
    while (*end && *end != '\r' && *end != '\n') ++end;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) --end;
    return std::string(p, static_cast<size_t>(end - p));
}

bool containsIgnoreCase(const std::string& haystack, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (nlen == 0 || haystack.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

CrashReportMeta peekCrashMeta(const std::string& path) {
    CrashReportMeta meta;
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return meta;
    // Module Info is typically ~3-5 KB into an Atmosphere crash report
    std::vector<char> buf(8192, '\0');
    size_t n = std::fread(buf.data(), 1, buf.size() - 1, fp);
    std::fclose(fp);
    buf[n] = '\0';

    meta.result = extractFieldAfter(buf.data(), "Result:");
    meta.programId = extractFieldAfter(buf.data(), "Program ID:");
    meta.exceptionType = extractFieldAfter(buf.data(), "Type:");

    const char* modSection = std::strstr(buf.data(), "Module 00:");
    if (modSection) {
        meta.moduleName = extractFieldAfter(modSection, "Name:");
    }
    meta.isThisApp = containsIgnoreCase(meta.moduleName, "nx-mod-manager") ||
                     containsIgnoreCase(meta.moduleName, "mod-manager");
    return meta;
}

std::vector<CrashReportEntry> findNewestCrashReports(int maxCount) {
    std::vector<CrashReportEntry> out;
    static const char* kCrashDir = "/atmosphere/crash_reports";
    DIR* dir = opendir(kCrashDir);
    if (!dir) return out;

    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string name(ent->d_name);
        if (!endsWithIgnoreCase(name, ".log")) continue;

        std::string full = std::string(kCrashDir) + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            CrashReportMeta meta = peekCrashMeta(full);
            out.push_back({std::move(name), std::move(full), st.st_mtime, std::move(meta)});
        }
    }
    closedir(dir);

    // Newest first; this app's own reports and game reports get separate budgets so old app crashes never push out
    // the game crash the user is actually troubleshooting
    std::sort(out.begin(), out.end(), [](const CrashReportEntry& a, const CrashReportEntry& b) {
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        return a.name > b.name;
    });
    std::vector<CrashReportEntry> picked;
    int appCount = 0, gameCount = 0;
    for (auto& e : out) {
        int& count = e.meta.isThisApp ? appCount : gameCount;
        int limit = e.meta.isThisApp ? maxCount : MAX_GAME_CRASH_REPORTS_TO_COPY;
        if (count >= limit) continue;
        ++count;
        picked.push_back(std::move(e));
    }
    return picked;
}

void clearDirectoryFiles(const std::string& dirPath) {
    DIR* dir = opendir(dirPath.c_str());
    if (!dir) return;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string full = dirPath + "/" + ent->d_name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            std::remove(full.c_str());
        }
    }
    closedir(dir);
}

/**
 * @brief Lists code mods (exefs/) and romfs replacements per title: two code mods hooking the same game code, or a
 *        partial romfs set mixed from several mods, are the usual reasons a game stops booting without a crash report.
 */
std::string collectContentModsSummary() {
    std::string out;
    static const char* kContentsDir = "/atmosphere/contents";
    DIR* dir = opendir(kContentsDir);
    if (!dir) return "  (none — /atmosphere/contents not found)\n";

    int titles = 0;
    constexpr int kMaxTitles = 48;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string tid(ent->d_name);
        if (tid.size() != 16) continue;

        std::string base = std::string(kContentsDir) + "/" + tid;
        std::string exefsDir = base + "/exefs";
        std::string romfsDir = base + "/romfs";
        struct stat st{};
        bool hasRomfs = stat(romfsDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        DIR* edir = opendir(exefsDir.c_str());
        if (!edir && !hasRomfs) continue;

        uint64_t appId = format::appIdFromHex(tid);
        std::string gameLabel;
        if (appId) {
            auto meta = gameNacp::getGameNACP(appId);
            gameLabel = !meta.name.empty() ? meta.name : gameNacp::getEnglishName(appId);
        }
        if (gameLabel.empty()) {
            if (auto mapped = TidMapCache::instance().findByTid(tid)) gameLabel = mapped->name;
        }
        int64_t installedVer = appId ? gameNacp::getInstalledUpdateVersion(appId) : -1;
        out += "  - " + tid + (gameLabel.empty() ? "" : " (" + gameLabel + ")") +
               (installedVer >= 0 ? " [consoleUpdate=" + std::to_string(installedVer) + "]" : "") + "\n";

        if (edir) {
            std::string files;
            int codeModules = 0;
            while (struct dirent* fent = readdir(edir)) {
                if (!fent->d_name || fent->d_name[0] == '.') continue;
                std::string fname(fent->d_name);
                std::string full = exefsDir + "/" + fname;
                long long sz = (stat(full.c_str(), &st) == 0) ? static_cast<long long>(st.st_size) : -1;
                if (startsWithIgnoreCase(fname, "subsdk")) ++codeModules;
                if (!files.empty()) files += ", ";
                files += fname + " (" + std::to_string(sz) + " B)";
            }
            closedir(edir);
            out += "      exefs: " + (files.empty() ? std::string("(empty)") : files) + "\n";
            if (codeModules > 1) out += "      ! " + std::to_string(codeModules) + " code modules (subsdk*) active at once\n";
        }
        if (hasRomfs) out += "      romfs: present\n";

        if (++titles >= kMaxTitles) {
            out += "  ... (truncated)\n";
            break;
        }
    }
    closedir(dir);
    return out.empty() ? "  (none found)\n" : out;
}

/** @brief Lists /atmosphere/exefs_patches sets: code patches applied by build id, invisible in contents/<TID>/exefs */
std::string collectExefsPatchesSummary() {
    static const char* kPatchesDir = "/atmosphere/exefs_patches";
    DIR* dir = opendir(kPatchesDir);
    if (!dir) return "  (none)\n";
    std::string out;
    int sets = 0;
    constexpr int kMaxSets = 48;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string setDir = std::string(kPatchesDir) + "/" + ent->d_name;
        DIR* sdir = opendir(setDir.c_str());
        if (!sdir) continue;
        std::string files;
        struct stat st{};
        while (struct dirent* fent = readdir(sdir)) {
            if (!fent->d_name || fent->d_name[0] == '.') continue;
            std::string full = setDir + "/" + fent->d_name;
            long long sz = (stat(full.c_str(), &st) == 0) ? static_cast<long long>(st.st_size) : -1;
            if (!files.empty()) files += ", ";
            files += std::string(fent->d_name) + " (" + std::to_string(sz) + " B)";
        }
        closedir(sdir);
        out += "  - " + std::string(ent->d_name) + ": " + (files.empty() ? std::string("(empty)") : files) + "\n";
        if (++sets >= kMaxSets) {
            out += "  ... (truncated)\n";
            break;
        }
    }
    closedir(dir);
    return out.empty() ? "  (none)\n" : out;
}

/** @brief Reads the msgpack string stored under key in an Atmosphere erpt report ("ErrorCode" -> "2168-0002") */
std::string msgpackStrField(const std::vector<uint8_t>& d, const std::string& key) {
    if (key.empty() || key.size() > 31) return {};
    std::string needle(1, static_cast<char>(0xA0 | key.size()));
    needle += key;
    auto it = std::search(d.begin(), d.end(), needle.begin(), needle.end());
    if (it == d.end()) return {};
    size_t p = static_cast<size_t>(it - d.begin()) + needle.size();
    if (p >= d.size()) return {};
    uint8_t tag = d[p++];
    size_t len = 0;
    if ((tag & 0xE0) == 0xA0) len = tag & 0x1F;
    else if (tag == 0xD9 && p < d.size()) len = d[p++];
    else return {};
    if (p + len > d.size() || len > 64) return {};
    std::string out(d.begin() + static_cast<std::ptrdiff_t>(p), d.begin() + static_cast<std::ptrdiff_t>(p + len));
    for (char c : out) {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) return {};
    }
    return out;
}

struct ErptEntry {
    std::string name;
    std::string fullPath;
    time_t mtime = 0;
};

/** @brief Newest Atmosphere error reports: games that fail before creport can catch them (loader errors, aborts) */
std::vector<ErptEntry> findNewestErptReports(int maxCount) {
    std::vector<ErptEntry> out;
    static const char* kErptDir = "/atmosphere/erpt_reports";
    DIR* dir = opendir(kErptDir);
    if (!dir) return out;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string full = std::string(kErptDir) + "/" + ent->d_name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 512 * 1024) {
            out.push_back({ent->d_name, std::move(full), st.st_mtime});
        }
    }
    closedir(dir);
    std::sort(out.begin(), out.end(), [](const ErptEntry& a, const ErptEntry& b) {
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        return a.name > b.name;
    });
    if (static_cast<int>(out.size()) > maxCount) out.resize(static_cast<size_t>(maxCount));
    return out;
}

std::string collectActiveCheatsSummary() {
    std::string out;
    static const char* kContentsDir = "/atmosphere/contents";
    DIR* dir = opendir(kContentsDir);
    if (!dir) return "  (none — /atmosphere/contents not found)\n";

    int shown = 0;
    constexpr int kMaxEntries = 64;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string tid(ent->d_name);
        if (tid.size() != 16) continue;

        std::string cheatsDir = std::string(kContentsDir) + "/" + tid + "/cheats";
        DIR* cdir = opendir(cheatsDir.c_str());
        if (!cdir) continue;

        uint64_t appId = format::appIdFromHex(tid);
        std::string gameLabel;
        if (appId) {
            auto meta = gameNacp::getGameNACP(appId);
            if (!meta.name.empty()) gameLabel = meta.name;
            else gameLabel = gameNacp::getEnglishName(appId);
        }
        if (gameLabel.empty()) {
            if (auto mapped = TidMapCache::instance().findByTid(tid)) {
                gameLabel = mapped->name;
            }
        }
        std::string nameTag = gameLabel.empty() ? "" : (" (" + gameLabel + ")");
        int64_t installedVer = appId ? gameNacp::getInstalledUpdateVersion(appId) : -1;
        std::string verTag = (installedVer >= 0) ? (" [consoleUpdate=" + std::to_string(installedVer) + "]") : "";

        while (struct dirent* cent = readdir(cdir)) {
            if (!cent->d_name || cent->d_name[0] == '.') continue;
            std::string fname(cent->d_name);
            if (!endsWithIgnoreCase(fname, ".txt")) continue;
            std::string full = cheatsDir + "/" + fname;
            struct stat st{};
            long long sz = (stat(full.c_str(), &st) == 0) ? static_cast<long long>(st.st_size) : -1;
            std::string kindTag;
            if (fname == "toggles.txt" || fname == "TOGGLES.TXT") {
                if (sz <= 0) {
                    kindTag = " [EdiZon toggles - EMPTY]";
                } else if (sz >= 65536) {
                    kindTag = " [EdiZon toggles - OVER 64KB!]";
                } else {
                    auto bytes = fs::readFile(full);
                    std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    kindTag = cheatSanitizer::isValidTogglesFile(text) ? " [EdiZon toggles]" : " [EdiZon toggles - CORRUPT!]";
                }
            } else if (sz >= 65536) {
                kindTag = " [OVER 64KB - REJECTED BY AMS!]";
            }
            out += "  - " + tid + nameTag + "/cheats/" + fname + " (" + std::to_string(sz) + " B)" + kindTag + verTag + "\n";
            if (++shown >= kMaxEntries) break;
        }
        closedir(cdir);
        if (shown >= kMaxEntries) {
            out += "  ... (truncated)\n";
            break;
        }
    }
    closedir(dir);
    return out.empty() ? "  (none found)\n" : out;
}

} // namespace

void init() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile) return;

    fs::ensureDir(config::logsDir);

    // Rotate previous_session.log -> previous_session_2.log, then session.log -> previous_session.log
    if (fs::fileExists(config::previousSessionLogPath)) {
        std::remove(config::previousSessionLogPath2);
        if (std::rename(config::previousSessionLogPath, config::previousSessionLogPath2) != 0) {
            copyFileStream(config::previousSessionLogPath, config::previousSessionLogPath2);
            std::remove(config::previousSessionLogPath);
        }
    }
    if (fs::fileExists(config::sessionLogPath)) {
        std::remove(config::previousSessionLogPath);
        if (std::rename(config::sessionLogPath, config::previousSessionLogPath) != 0) {
            copyFileStream(config::sessionLogPath, config::previousSessionLogPath);
            std::remove(config::sessionLogPath);
        }
    }

    g_logFile = std::fopen(config::sessionLogPath, "wb");
    g_bytesWritten = 0;
    g_truncatedNoticeWritten = false;
    if (!g_logFile) return;

    auto heap = deviceInfo::Memory::getHeapUsage();
    writeLineLocked("INFO", "Boot", "=== NX Mod Manager Reborn v" APP_VERSION " ===");
    writeLineLocked("INFO", "Boot",
        std::string("HOS=") + formatHosVersion() + " | AMS=" + formatAmsVersion() +
        " | Mode=" + appletModeLabel() +
        " | Heap=" + std::to_string(heap.usedMB) + "/" + std::to_string(heap.totalMB) + " MB" +
        " | Net=" + (deviceInfo::Network::isAvailable() ? "Online" : "Offline"));
    writeLineLocked("INFO", "Boot", std::string("NRO=") + config::getNroPath());
}

void attachBorealisLogger() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_brlsAttached) return;

    g_brlsSub = brls::Logger::getLogEvent()->subscribe(
        [](brls::Logger::TimePoint, brls::LogLevel level, std::string msg) {
            if (level == brls::LogLevel::LOG_ERROR) {
                error("Borealis", msg);
            } else if (level == brls::LogLevel::LOG_WARNING) {
                // Skip benign SwitchFontLoader probe warning (app intentionally uses HOS system shared fonts)
                if (msg.find("Cannot find custom font") != std::string::npos) return;
                warn("Borealis", msg);
            } else if (level == brls::LogLevel::LOG_INFO &&
                       (msg.find("Exiting") != std::string::npos ||
                        msg.find("AppletHookType_") != std::string::npos ||
                        msg.find("AppletFocusState_") != std::string::npos)) {
                info("Borealis", msg);
            }
        });
    g_brlsAttached = true;
}

void detachBorealisLogger() {
    brls::Event<brls::Logger::TimePoint, brls::LogLevel, std::string>::Subscription sub;
    bool wasAttached = false;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (!g_brlsAttached) return;
        sub = g_brlsSub;
        g_brlsAttached = false;
        wasAttached = true;
    }
    if (wasAttached) {
        brls::Logger::getLogEvent()->unsubscribe(sub);
    }
}

void shutdown() {
    detachBorealisLogger();
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_logFile) return;
    writeLineLocked("INFO", "Shutdown", "=== Clean session end ===");
    std::fflush(g_logFile);
    std::fclose(g_logFile);
    g_logFile = nullptr;
}

void info(const char* tag, const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    writeLineLocked("INFO", tag, message);
}

void warn(const char* tag, const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    writeLineLocked("WARN", tag, message);
}

void error(const char* tag, const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    writeLineLocked("ERROR", tag, message);
}

CollectResult collectDiagnosticBundle(const std::string& extraContext) {
    CollectResult res;
    res.exportDir = config::logExportDir;

    if (!fs::ensureDir(config::logExportDir)) {
        res.error = "Failed to create export directory: " + res.exportDir;
        error("LogExport", res.error);
        return res;
    }

    std::string exportBase(config::logExportDir);
    if (!exportBase.empty() && exportBase.back() != '/') exportBase.push_back('/');

    std::vector<std::string> exportedFiles;

    // 1. Flush and temporarily close active session.log so Switch Horizon OS releases
    //    its exclusive write lock on sdmc:, allowing both copy and tail-read to succeed.
    bool copiedCurrentSession = false;
    std::string currentSessionTail = "(file empty or not found)\n";
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        writeLineLocked("INFO", "LogExport", "Collecting diagnostic bundle to " + res.exportDir);
        if (g_logFile) {
            std::fflush(g_logFile);
            std::fclose(g_logFile);
            g_logFile = nullptr;
        }
        if (fs::fileExists(config::sessionLogPath)) {
            copiedCurrentSession = copyFileStream(config::sessionLogPath, exportBase + "session.log");
            currentSessionTail = readTailLines(config::sessionLogPath, TAIL_LINES_IN_REPORT);
        }
        g_logFile = std::fopen(config::sessionLogPath, "ab");
    }
    if (copiedCurrentSession) {
        exportedFiles.push_back("session.log");
    }

    // 2. Copy previous_session.log & previous_session_2.log
    if (fs::fileExists(config::previousSessionLogPath) &&
        copyFileStream(config::previousSessionLogPath, exportBase + "previous_session.log")) {
        exportedFiles.push_back("previous_session.log");
    }
    if (fs::fileExists(config::previousSessionLogPath2) &&
        copyFileStream(config::previousSessionLogPath2, exportBase + "previous_session_2.log")) {
        exportedFiles.push_back("previous_session_2.log");
    }

    // 3. Copy setting.json
    if (fs::fileExists(config::settingsPath) && copyFileStream(config::settingsPath, exportBase + "setting.json")) {
        exportedFiles.push_back("setting.json");
    }

    // 4. Copy up to 3 newest Atmosphere crash reports if present (app crashes prioritized)
    auto crashReports = findNewestCrashReports(MAX_CRASH_REPORTS_TO_COPY);
    std::string crashExportDir = exportBase + "crash_reports";
    if (fs::dirExists(crashExportDir)) clearDirectoryFiles(crashExportDir); // never ship stale reports from an older export
    if (!crashReports.empty() && fs::ensureDir(crashExportDir)) {
        for (const auto& cr : crashReports) {
            std::string dst = crashExportDir + "/" + cr.name;
            if (copyFileStream(cr.fullPath, dst)) {
                res.copiedCrashReports++;
                std::string originTag = cr.meta.isThisApp
                    ? "[THIS APP]"
                    : ("[EXTERNAL: " + (cr.meta.moduleName.empty() ? std::string("unknown") : cr.meta.moduleName) + "]");
                std::string label = "crash_reports/" + cr.name + " " + originTag + " (" + formatTimeT(cr.mtime);
                if (!cr.meta.result.empty()) label += " | Result: " + cr.meta.result;
                if (!cr.meta.exceptionType.empty()) label += " | " + cr.meta.exceptionType;
                if (!cr.meta.programId.empty()) label += " | TID: " + cr.meta.programId;
                label += ")";
                exportedFiles.push_back(std::move(label));
            }
        }
    }

    // 4b. Atmosphere error reports (error code of every "The software was closed because an error occurred")
    std::string erptSummary;
    auto erptReports = findNewestErptReports(MAX_ERPT_REPORTS_TO_COPY);
    std::string erptExportDir = exportBase + "erpt_reports";
    if (fs::dirExists(erptExportDir)) clearDirectoryFiles(erptExportDir);
    if (!erptReports.empty() && fs::ensureDir(erptExportDir)) {
        for (const auto& er : erptReports) {
            auto bytes = fs::readFile(er.fullPath);
            std::string code = msgpackStrField(bytes, "ErrorCode");
            std::string program = msgpackStrField(bytes, "ProgramId");
            if (program.empty()) program = msgpackStrField(bytes, "ApplicationId");
            erptSummary += "  - " + formatTimeT(er.mtime) + "  error " + (code.empty() ? std::string("?") : code) +
                           (program.empty() ? "" : "  program " + program) + "  (" + er.name + ")\n";
            if (copyFileStream(er.fullPath, erptExportDir + "/" + er.name)) exportedFiles.push_back("erpt_reports/" + er.name);
        }
    }

    // 5. Build consolidated human-readable diagnostic_report.txt
    auto heap = deviceInfo::Memory::getHeapUsage();
    auto activeProv = StoreProviderRegistry::instance().activeProvider();

    std::string report;
    report.reserve(16 * 1024);
    report += "==========================================================\n";
    report += "  NX Mod Manager Reborn - Diagnostic Log Report\n";
    report += "==========================================================\n";
    report += "Generated At    : " + formatTimestampNow() + "\n";
    report += "App Version     : v" APP_VERSION "\n";
    report += "NRO Path        : " + std::string(config::getNroPath()) + "\n";
    report += "Horizon OS      : " + formatHosVersion() + "\n";
    report += "Atmosphere      : " + formatAmsVersion() + "\n";
    report += "Runtime Mode    : " + std::string(appletModeLabel()) + "\n";
    report += "Heap Usage      : " + std::to_string(heap.usedMB) + " / " + std::to_string(heap.totalMB) + " MB\n";
    report += "Network         : " + std::string(deviceInfo::Network::isAvailable() ? "Connected" : "Offline") + "\n";
    report += "Active Source   : " + (activeProv ? activeProv->providerKey() : std::string("none")) + "\n";
    report += "TID Map Cache   : v" + std::to_string(TidMapCache::instance().loadedVersion()) +
              " (" + std::to_string(TidMapCache::instance().entryCount()) + " entries)\n";
    if (!extraContext.empty()) {
        report += "Extra Context   : " + extraContext + "\n";
    }
    report += "Export Dir      : " + exportBase + "\n";
    report += "Crash Reports   : " + std::to_string(res.copiedCrashReports) + " copied from /atmosphere/crash_reports/\n";
    report += "\nExported Files:\n";
    report += "  - diagnostic_report.txt\n";
    for (const auto& f : exportedFiles) {
        report += "  - " + f + "\n";
    }

    report += "\nCode (exefs) / romfs Mods on SD:\n";
    report += collectContentModsSummary();
    report += "\nExefs Patches (/atmosphere/exefs_patches):\n";
    report += collectExefsPatchesSummary();
    report += "\nSaltyNX (injects into every game unless excluded with X<TID>):\n";
    report += saltyNx::diagnosticSummary();
    report += "\nRecent Error Reports (/atmosphere/erpt_reports):\n";
    report += erptSummary.empty() ? std::string("  (none)\n") : erptSummary;
    report += "\nActive Atmosphere Cheats on SD:\n";
    report += collectActiveCheatsSummary();

    report += "\n==========================================================\n";
    report += "  PREVIOUS SESSION LOG (last " + std::to_string(TAIL_LINES_IN_REPORT) + " lines)\n";
    report += "==========================================================\n";
    report += readTailLines(config::previousSessionLogPath, TAIL_LINES_IN_REPORT);

    report += "\n==========================================================\n";
    report += "  CURRENT SESSION LOG (last " + std::to_string(TAIL_LINES_IN_REPORT) + " lines)\n";
    report += "==========================================================\n";
    report += currentSessionTail;

    std::string reportPath = exportBase + "diagnostic_report.txt";
    if (fs::writeFile(reportPath, report.data(), report.size()) != 0) {
        res.error = "Failed to write " + reportPath;
        error("LogExport", res.error);
        return res;
    }

    res.totalFiles = static_cast<int>(exportedFiles.size()) + 1;
    res.success = true;
    info("LogExport", "Export complete: " + std::to_string(res.totalFiles) + " files (" +
                      std::to_string(res.copiedCrashReports) + " crash reports)");
    return res;
}

} // namespace appLog
