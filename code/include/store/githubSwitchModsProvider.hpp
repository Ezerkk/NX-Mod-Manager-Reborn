/**
 * GitHubSwitchModsProvider - Clean-room GitHub Switch Mods store provider (GPL-2.0)
 *
 * Powers these public Nintendo Switch community mod repositories:
 *   1. cucholix/NX-IPS-romfs-compilation (MIT License)
 *      Switch graphics, resolution, IPS & RomFS mods by cucholix, ECLIPSE00074,
 *      MasaGratoR, theboy181, Fl4sh_, StevensND, Hazerou, KeatonTheBot, and contributors.
 *   2. theboy181/switch-ptchtxt-mods
 *      Switch FPS, resolution, ultrawide & visual .pchtxt patches by theboy181.
 *   3. Kenji-NX/switch-pchtxt-mods
 *      Resolution, FPS and visual .pchtxt patches by KeatonTheBot.
 *   4. StevensND/switch-port-mods and StevensND/ue4-emuswitch-60fps
 *      60 FPS, resolution and visual patches by StevensND.
 *
 * Uses a single ETag-cached GitHub git-tree query (with SD disk cache fallback)
 * and zero-rate-limit raw.githubusercontent.com CDN downloads.
 */

#pragma once

#include "store/modStoreProvider.hpp"

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class GitHubSwitchModsProvider final : public IModStoreProvider {
public:
    explicit GitHubSwitchModsProvider(StoreProviderId providerId);

    StoreProviderId id() const override { return m_providerId; }
    std::string providerKey() const override;
    std::string displayName() const override;

    bool supportsCategories() const override;
    bool supportsSorting() const override { return false; }
    bool supportsScreenshots() const override { return false; }

    api::game::GameListResult fetchGameList(
        int page,
        int limit,
        const std::string& keyword,
        StoreGameFilter filter,
        const std::vector<uint64_t>& installedTids,
        std::stop_token token) override;

    api::game::NameResult fetchGameName(const std::string& tid, std::stop_token token) override;

    api::game::IconResult fetchGameIcon(
        const std::string& gameTid,
        const api::game::IconCacheValidator& validator,
        std::stop_token token) override;

    StoreCategoryListResult fetchCategories(
        const std::string& gameTid,
        const std::string& gameNameHint,
        std::stop_token token) override;

    api::mod::ModListResult fetchModList(
        const StoreModQuery& query,
        std::stop_token token) override;

    api::mod::ModDetailResult fetchModDetail(
        const StoreModDetailRequest& request,
        std::stop_token token) override;

    bool inspectFileStructure(
        api::mod::StoreFileInfo& file,
        std::stop_token token) override;

    api::mod::ScreenshotResult fetchScreenshot(
        const std::string& imageUrl,
        std::stop_token token) override;

    api::ApiResult downloadModFile(
        const api::mod::StoreFileInfo& file,
        const std::string& destPath,
        DownloadProgressCallback progress,
        std::stop_token token) override;

    api::mod::ModUpdateCheckResult checkModUpdates(
        const std::string& gameTid,
        const std::string& modsJson,
        std::stop_token token) override;

    void refreshCatalog() override;

private:
    struct RepoModEntry {
        int modId = 0;
        std::string externalId;
        std::string gameTid;
        std::string gameName;
        std::string folderPath;       // Repo-relative folder path (e.g. "A/Astral Chain" or "Bayonetta 3/[01004A4010FEA000]/1.2.0")
        std::string descriptionPath;  // Repo-relative path to description.txt (cucholix), empty if none
        std::string modName;
        std::string modType;          // "graphics", "performance", "other"
        std::string categoryId;       // Version or type key
        std::string categoryName;
        std::string gameVersion;
        std::string author;
        std::string authorLink;
        std::string profileUrl;
        std::string fingerprint;
        int64_t primarySize = 0;
        bool switchBuild = false;     // The author made this file for real Switch hardware, not for emulators
        std::vector<api::mod::StoreFileInfo> files;
    };

    struct RepoGameEntry {
        std::string tid;              // 16-char uppercase Switch Base TID (or synthetic key if unmapped future game)
        std::string name;
        std::string normName;
        int modCount = 0;
        std::vector<std::string> versions; // Distinct game versions (used as categories by the patch sources)
    };

    struct DescCacheItem {
        std::string path;
        std::string text;
    };

    std::string repoSlug() const;
    std::string repoBranch() const;
    std::string treeCachePath() const;
    std::string etagCachePath() const;

    bool needsInstalledTidsLocked(const std::vector<uint64_t>& installedTids) const;
    bool ensureIndexLoaded(const std::vector<uint64_t>& installedTids, std::stop_token token, std::string& outError);
    void loadCucholixTidMapLocked();
    void syncRemoteCucholixTidMap(std::stop_token token, bool forceRefresh);
    bool parseCucholixTidJsonLocked(const char* data, size_t size);
    bool parseTreeLocked(
        const char* jsonData,
        size_t jsonSize,
        const std::vector<uint64_t>& installedTids);
    bool parseCucholixTreeLocked(
        const char* jsonData,
        size_t jsonSize,
        const std::vector<uint64_t>& installedTids);
    bool parsePatchTreeLocked(const char* jsonData, size_t jsonSize);

    std::string fetchRawTextCached(const std::string& repoRelPath, std::stop_token token);
    std::string findMatchingGameTidLocked(const std::string& gameTid, const std::string& gameNameHint) const;

    StoreProviderId m_providerId;

    mutable std::mutex m_mutex;
    std::mutex m_fetchMutex; // Single-flight guard preventing concurrent GitHub tree fetches & SD cache write races
    bool m_indexLoaded = false;
    bool m_forceIndexRefresh = false;
    std::chrono::steady_clock::time_point m_lastIndexCheck{};
    bool m_cucholixMapLoaded = false;
    bool m_cucholixRemoteChecked = false;
    std::vector<uint64_t> m_lastInstalledTids; // Last non-empty installed-title list, reused when the index reloads
    std::chrono::steady_clock::time_point m_lastCucholixRemoteCheck{};
    std::unordered_map<std::string, std::string> m_cucholixTidMap; // "A/Astral Chain" -> "01007300020FA000"
    std::vector<RepoGameEntry> m_games;
    std::unordered_map<std::string, std::vector<RepoModEntry>> m_modsByTid;
    std::unordered_map<std::string, RepoModEntry> m_modByExtId;
    std::vector<DescCacheItem> m_descCache;
};
