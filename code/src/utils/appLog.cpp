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
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/gameNacp.hpp"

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
constexpr int MAX_CRASH_REPORTS_TO_COPY = 3;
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

struct CrashReportEntry {
    std::string name;
    std::string fullPath;
    time_t mtime = 0;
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

std::string peekCrashResultLine(const std::string& path) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return "";
    char buf[512];
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    buf[n] = '\0';
    const char* p = std::strstr(buf, "Result:");
    if (!p) return "";
    p += 7;
    while (*p == ' ' || *p == '\t') ++p;
    const char* end = p;
    while (*end && *end != '\r' && *end != '\n') ++end;
    return std::string(p, static_cast<size_t>(end - p));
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
            out.push_back({std::move(name), std::move(full), st.st_mtime});
        }
    }
    closedir(dir);

    // Sort newest first by modification time, breaking ties lexicographically descending
    // (Atmosphere crash filenames contain hex timestamps, so descending name is also newest first)
    std::sort(out.begin(), out.end(), [](const CrashReportEntry& a, const CrashReportEntry& b) {
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        return a.name > b.name;
    });

    if (static_cast<int>(out.size()) > maxCount) {
        out.resize(static_cast<size_t>(maxCount));
    }
    return out;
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

std::string collectActiveCheatsSummary() {
    std::string out;
    static const char* kContentsDir = "/atmosphere/contents";
    DIR* dir = opendir(kContentsDir);
    if (!dir) return "  (none — /atmosphere/contents not found)\n";

    int shown = 0;
    constexpr int kMaxEntries = 32;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string tid(ent->d_name);
        if (tid.size() != 16) continue;

        std::string cheatsDir = std::string(kContentsDir) + "/" + tid + "/cheats";
        DIR* cdir = opendir(cheatsDir.c_str());
        if (!cdir) continue;

        uint64_t appId = format::appIdFromHex(tid);
        int64_t installedVer = appId ? gameNacp::getInstalledUpdateVersion(appId) : -1;
        std::string verTag = (installedVer >= 0) ? (" [consoleUpdate=" + std::to_string(installedVer) + "]") : "";

        while (struct dirent* cent = readdir(cdir)) {
            if (!cent->d_name || cent->d_name[0] == '.') continue;
            std::string fname(cent->d_name);
            if (!endsWithIgnoreCase(fname, ".txt")) continue;
            std::string full = cheatsDir + "/" + fname;
            struct stat st{};
            long long sz = (stat(full.c_str(), &st) == 0) ? static_cast<long long>(st.st_size) : -1;
            out += "  - " + tid + "/cheats/" + fname + " (" + std::to_string(sz) + " B)" + verTag + "\n";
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

    // Rotate previous session.log -> previous_session.log so any crash on the last run is preserved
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
        std::string("HOS=") + formatHosVersion() +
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

    // 2. Copy previous_session.log (contains shutdown trace if previous run crashed on exit)
    if (fs::fileExists(config::previousSessionLogPath) &&
        copyFileStream(config::previousSessionLogPath, exportBase + "previous_session.log")) {
        exportedFiles.push_back("previous_session.log");
    }

    // 3. Copy setting.json
    if (fs::fileExists(config::settingsPath) && copyFileStream(config::settingsPath, exportBase + "setting.json")) {
        exportedFiles.push_back("setting.json");
    }

    // 4. Copy up to 3 newest Atmosphere crash reports if present
    auto crashReports = findNewestCrashReports(MAX_CRASH_REPORTS_TO_COPY);
    std::string crashExportDir = exportBase + "crash_reports";
    if (!crashReports.empty() && fs::ensureDir(crashExportDir)) {
        clearDirectoryFiles(crashExportDir);
        for (const auto& cr : crashReports) {
            std::string dst = crashExportDir + "/" + cr.name;
            if (copyFileStream(cr.fullPath, dst)) {
                res.copiedCrashReports++;
                std::string label = "crash_reports/" + cr.name + " (" + formatTimeT(cr.mtime);
                std::string resultLine = peekCrashResultLine(cr.fullPath);
                if (!resultLine.empty()) label += " | Result: " + resultLine;
                label += ")";
                exportedFiles.push_back(std::move(label));
            }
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
