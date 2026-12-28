/**
 * AppUpdater - 应用更新管理实现
 */

#include "core/appUpdater.hpp"
#include "common/config.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include <borealis/core/application.hpp>
#include <cstdio>
#include <cstring>
#include <switch.h>

namespace {

std::string stripSdmcPrefix(const std::string& path) {
    if (path.size() >= 5 && path.compare(0, 5, "sdmc:") == 0) {
        return path.substr(5);
    }
    return path;
}

bool copyFileFallback(const std::string& src, const std::string& dst) {
    std::FILE* in = std::fopen(src.c_str(), "rb");
    if (!in) return false;
    std::FILE* out = std::fopen(dst.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }
    char buf[64 * 1024];
    bool ok = true;
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), in);
        if (n > 0 && std::fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
        if (n < sizeof(buf)) {
            if (std::ferror(in)) ok = false;
            break;
        }
    }
    if (std::fflush(out) != 0) ok = false;
    if (std::fclose(out) != 0) ok = false;
    std::fclose(in);
    if (!ok) std::remove(dst.c_str());
    return ok;
}

} // namespace

AppUpdater& AppUpdater::instance() {
    static AppUpdater s;
    return s;
}

void AppUpdater::check(std::stop_token token, const std::string& localVersion) {
    auto result = api::app::fetchLatest(token);
    if (token.stop_requested()) return;
    if (!result.success) {
        appLog::warn("Updater", "Update check failed: " + result.error);
        return;
    }
    applyResult(result, localVersion);
    appLog::info("Updater", "Checked latest release: remote=" + m_tagName +
                 " local=v" + localVersion + (m_hasUpdate ? " (update available)" : " (up to date)"));
}

void AppUpdater::applyResult(api::app::LatestResult& result, const std::string& localVersion) {
    m_tagName = std::move(result.tagName);
    m_publishTime = format::timeAgo(result.publishTime);
    m_releaseNotesZh = std::move(result.releaseNotesZh);
    m_releaseNotesEn = std::move(result.releaseNotesEn);
    m_hasUpdate = format::versionCode(m_tagName) > format::versionCode(localVersion);
}

api::app::VersionHistoryResult AppUpdater::fetchVersionHistory(std::stop_token token) {
    return api::app::fetchVersionHistory(token);
}

api::ApiResult AppUpdater::download(std::stop_token token, std::function<bool(size_t total, size_t now)> progressCb) {
    std::string tmpPath = std::string(config::appUpdateDir) + "temp/update.nro";
    appLog::info("Updater", "Downloading update " + m_tagName + " to " + tmpPath);
    auto res = api::app::download(tmpPath, progressCb, token);
    if (!res.success && !token.stop_requested()) {
        appLog::error("Updater", "Download failed: " + res.error);
    }
    return res;
}

bool AppUpdater::validateDownloadedUpdate() const {
    std::string nroPath = config::getNroPath();
    std::string tmpPath = std::string(config::appUpdateDir) + "temp/update.nro";
    if (nroPath.empty()) {
        appLog::error("Updater", "Cannot install update: empty NRO path");
        return false;
    }

    // Validate downloaded update.nro before touching the existing NRO:
    // must be >= 64 KB and carry valid Switch NRO magic "NRO0" at offset 0x10.
    std::FILE* fp = std::fopen(tmpPath.c_str(), "rb");
    if (!fp) {
        appLog::error("Updater", "Downloaded update file missing: " + tmpPath);
        return false;
    }
    bool validNro = false;
    long sz = 0;
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        sz = std::ftell(fp);
        if (sz >= 64 * 1024 && std::fseek(fp, 0x10, SEEK_SET) == 0) {
            char magic[4] = {};
            if (std::fread(magic, 1, 4, fp) == 4 && std::memcmp(magic, "NRO0", 4) == 0) {
                validNro = true;
            }
        }
    }
    std::fclose(fp);
    if (!validNro) {
        appLog::error("Updater", "Invalid NRO header/size (" + std::to_string(sz) + " B); keeping existing NRO");
        std::remove(tmpPath.c_str());
        return false;
    }
    return true;
}

void AppUpdater::requestInstallOnExit() {
    m_pendingInstall.store(true, std::memory_order_release);
}

bool AppUpdater::hasPendingInstall() const {
    return m_pendingInstall.load(std::memory_order_acquire);
}

bool AppUpdater::install() {
    m_pendingInstall.store(false, std::memory_order_release);
    if (!validateDownloadedUpdate()) return false;

    std::string nroPath = stripSdmcPrefix(config::getNroPath());
    std::string tmpPath = stripSdmcPrefix(std::string(config::appUpdateDir) + "temp/update.nro");

    // Unmount romfs to release the read handle on the running NRO (safe after mainLoop() exits)
    romfsExit();

    // Atomic backup & replace: back up current NRO to .bak and restore on any failure
    std::string bakPath = nroPath + ".bak";
    std::remove(bakPath.c_str());
    bool backedUp = (std::rename(nroPath.c_str(), bakPath.c_str()) == 0);
    if (!backedUp) {
        std::remove(nroPath.c_str());
    }

    bool replaced = (std::rename(tmpPath.c_str(), nroPath.c_str()) == 0);
    if (!replaced) {
        // Fallback if rename failed across paths
        replaced = copyFileFallback(tmpPath, nroPath);
        if (replaced) std::remove(tmpPath.c_str());
    }

    if (!replaced) {
        appLog::error("Updater", "Failed to move update.nro into place (" + nroPath + "); restoring backup");
        if (backedUp) {
            std::rename(bakPath.c_str(), nroPath.c_str());
        }
        std::remove(tmpPath.c_str());
        return false;
    }

    if (backedUp) {
        std::remove(bakPath.c_str());
    }
    appLog::info("Updater", "Update installed cleanly to " + nroPath);
    return true;
}

bool AppUpdater::scheduleRestart() const {
    const char* nroPath = config::getNroPath();
    if (!nroPath || nroPath[0] == '\0') {
        appLog::warn("Updater", "Cannot schedule restart: empty NRO path");
        return false;
    }
    if (!envHasNextLoad()) {
        appLog::warn("Updater", "Loader does not support envSetNextLoad; exiting to menu");
        return false;
    }
    std::string quotedArgv = std::string("\"") + nroPath + "\"";
    Result rc = envSetNextLoad(nroPath, quotedArgv.c_str());
    if (R_FAILED(rc)) {
        appLog::error("Updater", "envSetNextLoad failed for " + std::string(nroPath));
        return false;
    }
    appLog::info("Updater", "Scheduled self-restart: " + std::string(nroPath));
    return true;
}

bool AppUpdater::hasUpdate() const {
    return m_hasUpdate;
}

const std::string& AppUpdater::tagName() const {
    return m_tagName;
}

const std::string& AppUpdater::publishTime() const {
    return m_publishTime;
}

const std::string& AppUpdater::releaseNotes() const {
    static const std::string empty;
    auto lang = brls::Application::getLocale();
    if (lang == "zh-Hans" || lang == "zh-Hant") return m_releaseNotesZh.empty() ? m_releaseNotesEn : m_releaseNotesZh;
    return m_releaseNotesEn.empty() ? empty : m_releaseNotesEn;
}
