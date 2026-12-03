/**
 * GitHubCheatsProvider - Public GitHub Switch cheats database provider (GPL-2.0)
 *
 * Fetches Nintendo Switch Atmosphere cheats by Title ID and Build ID directly from
 * public GitHub repositories (default: CostelaCNX/switch-cheats-db, maintained by
 * CostelaBR with daily automated updates combining HamletDuFromage, CheatSlips,
 * GBAtemp, and NX-60FPS-RES-GFX-Cheats), supporting Gameplay Cheats (cheats/<TID>.json),
 * 60FPS/Graphics Cheats (cheats_gfx/<TID>.json), and GBAtemp Cheats
 * (cheats_gbatemp/<TID>.json), plus custom repositories storing raw <BUILD_ID>.txt
 * files under cheats/<TID>/.
 */

#pragma once

#include "store/modStoreProvider.hpp"
#include "utils/cheatSanitizer.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class GitHubCheatsProvider final : public IModStoreProvider {
public:
    StoreProviderId id() const override { return StoreProviderId::GitHubCheats; }
    std::string providerKey() const override { return "github_cheats"; }
    std::string displayName() const override;

    bool supportsCategories() const override { return true; }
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
    struct CachedJsonEntry {
        std::string key;
        std::string body;
        bool notFound = false;
        std::chrono::steady_clock::time_point fetchedAt{};
    };

    struct BuildVersionInfo {
        std::unordered_map<std::string, std::string> bidToLabel;
        std::unordered_map<int64_t, std::string> versionToBid;
        int64_t latestVersion = -1;
    };

    struct MergedBuildPack {
        std::string buildId;
        cheatSanitizer::SanitizeResult sanitized;
        std::string fingerprint;
    };

    struct AllVersionsPack {
        std::vector<MergedBuildPack> builds;
        std::string combinedFingerprint;
        size_t totalBytes = 0;
        size_t totalCodes = 0;
        std::string attribution;
    };

    struct CheatRepoSource {
        std::string repo;
        std::string branch;
        bool isMirror = false;
    };

    std::string getRepo() const;
    std::string getBranch() const;
    std::vector<CheatRepoSource> getRepoSources() const;

    /** @brief Fetch a JSON file from a specific GitHub repo via raw.githubusercontent.com with bounded RAM LRU cache */
    bool fetchRawJsonFromRepoCached(
        const std::string& repo,
        const std::string& branch,
        const std::string& relPath,
        std::string& outBody,
        long& outHttpStatus,
        std::stop_token token);

    /** @brief Fetch a JSON file from the primary configured repo */
    bool fetchRawJsonCached(const std::string& relPath, std::string& outBody, long& outHttpStatus, std::stop_token token);

    /** @brief Collect & merge cheat blocks for a sourceDir across all active cheat DB repos */
    void collectSourceDirCheats(
        const std::string& sourceDir,
        const std::string& tidUpper,
        bool skipRedundantMirrorSubdirs,
        std::map<std::string, std::vector<cheatSanitizer::CheatBlock>>& outByBid,
        std::unordered_map<std::string, size_t>& outDroppedByBid,
        std::string& outAttribution,
        bool& outAnyNetworkSuccess,
        bool& outAnyNotFound,
        std::stop_token token);

    /** @brief Map Build ID <-> human-readable game version hint from versions/<TID>.json across active repos */
    BuildVersionInfo fetchBuildVersionInfo(const std::string& tidUpper, std::stop_token token);

    /** @brief Collect & merge all Build IDs across cheats/, cheats_gbatemp/, cheats_gfx/ and mirror DB into Atmosphere-valid files */
    AllVersionsPack buildAllVersionsPack(const std::string& tidUpper, std::stop_token token);

    std::mutex m_cacheMutex;
    std::vector<CachedJsonEntry> m_jsonCache; // Bounded RAM LRU cache for Applet Mode safety
};
