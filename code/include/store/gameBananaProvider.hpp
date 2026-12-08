/**
 * GameBananaProvider - Clean-room GameBanana API v11 store provider
 *
 * Implements IModStoreProvider against GameBanana's public REST API v11
 * using NX-Mod-Manager's libcurl (http.hpp) and yyjson libraries under GPL-2.0.
 */

#pragma once

#include "store/modStoreProvider.hpp"
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

class GameBananaProvider final : public IModStoreProvider {
public:
    StoreProviderId id() const override { return StoreProviderId::GameBanana; }
    std::string providerKey() const override { return "gamebanana"; }
    std::string displayName() const override;
    bool supportsCategories() const override { return true; }
    bool supportsSorting() const override { return true; }
    bool supportsScreenshots() const override { return true; }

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
    int resolveGameBananaId(const std::string& gameTid, const std::string& gameNameHint, std::stop_token token);
    int searchGameBananaIdByName(const std::string& englishName, std::stop_token token);
    std::string fetchGameImageUrl(int gbId, std::stop_token token);

    struct CachedCategoryList {
        std::chrono::steady_clock::time_point fetchedAt;
        StoreCategoryListResult result;
    };

    struct CachedModListPage {
        std::chrono::steady_clock::time_point fetchedAt;
        api::mod::ModListResult result;
    };

    struct CachedFileInspect {
        std::chrono::steady_clock::time_point fetchedAt;
        api::mod::StoreFileCompat compatibility = api::mod::StoreFileCompat::Unknown;
        std::string compatibilitySummary;
        bool hasRomfs = false;
        bool hasExefs = false;
        bool hasExefsPatches = false;
        bool hasCheats = false;
        bool hasPchtxt = false;
        bool hasArcropolis = false;
        bool hasUnrealPak = false;
        bool hasBareRomfs = false;
        bool hasPcFiles = false;
        bool hasPcModManagerPkg = false;
        bool hasLooseUiIcons = false;
    };

    mutable std::mutex m_cacheMutex;
    std::unordered_map<int, std::string> m_gameImageUrlCache;
    std::unordered_set<int> m_detectedMixedPcGames;
    std::unordered_map<int, CachedCategoryList> m_categoryCache;
    std::unordered_map<std::string, CachedModListPage> m_modListCache;
    std::unordered_map<std::string, CachedFileInspect> m_fileInspectCache;
};
