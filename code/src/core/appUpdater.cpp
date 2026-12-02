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

AppUpdater& AppUpdater::instance() {
    static AppUpdater s;
    return s;
}

void AppUpdater::check(std::stop_token token, const std::string& localVersion) {
    auto result = api::app::fetchLatest(token);
    if (token.stop_requested()) return;
    if (!result.success) return;
    applyResult(result, localVersion);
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
    return api::app::download(tmpPath, progressCb, token);
}

bool AppUpdater::install() {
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
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        long sz = std::ftell(fp);
        if (sz >= 64 * 1024 && std::fseek(fp, 0x10, SEEK_SET) == 0) {
            char magic[4] = {};
            if (std::fread(magic, 1, 4, fp) == 4 && std::memcmp(magic, "NRO0", 4) == 0) {
                validNro = true;
            }
        }
    }
    std::fclose(fp);
    if (!validNro) {
        appLog::error("Updater", "Invalid NRO header/size in downloaded update; keeping existing NRO");
        std::remove(tmpPath.c_str());
        return false;
    }

    // 释放 romfs 挂载，解除对运行中 NRO 文件的读句柄锁定
    romfsExit();

    // 原子备份替换：先备份旧 NRO 为 .bak，替换失败时立即恢复，避免丢失原应用
    std::string bakPath = nroPath + ".bak";
    std::remove(bakPath.c_str());
    bool backedUp = (std::rename(nroPath.c_str(), bakPath.c_str()) == 0);
    if (!backedUp) {
        std::remove(nroPath.c_str());
    }

    if (std::rename(tmpPath.c_str(), nroPath.c_str()) != 0) {
        appLog::error("Updater", "Failed to move update.nro into place; restoring backup");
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
