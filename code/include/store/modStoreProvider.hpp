/**
 * IModStoreProvider - Abstract online mod/cheat store provider interface
 *
 * Decouples all store UI pages from concrete online backends (GameBanana,
 * GitHub Cheats, Stub/Mock, etc.).
 */

#pragma once

#include "api/apiResult.hpp"
#include "api/game.hpp"
#include "api/mod.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

/** @brief Identifier for built-in store providers */
enum class StoreProviderId {
    GameBanana,
    CucholixMods,
    TheBoy181Mods,
    KenjiNxMods,
    StevensNdMods,
    StevensNdUnrealMods,
    GitHubCheats,
    Stub,
};

/** @brief Category entry exposed by a store provider */
struct StoreCategory {
    std::string id;
    std::string name;
};

/** @brief Category list result */
struct StoreCategoryListResult : api::ApiResult {
    std::vector<StoreCategory> categories;
};

/** @brief Parameters for querying a game's mod/cheat list */
struct StoreModQuery {
    std::string gameTid;
    std::string gameNameHint;
    int page = 1;
    int limit = 20;
    std::string sort = "latest"; // "latest", "download", "like"
    std::string keyword;
    std::string categoryId;
    bool switchOnly = true;      // Filter out PC-only / non-Switch-compatible mods
};

/** @brief Parameters for querying a single mod/cheat detail */
struct StoreModDetailRequest {
    int modId = 0;
    std::string externalId;
    std::string gameTid;
    std::string gameNameHint;
};

/** @brief Game list filter mode mirrored from StoreGameManager */
enum class StoreGameFilter {
    All = 0,
    Installed = 1,
    NotInstalled = 2,
};

using DownloadProgressCallback = std::function<bool(size_t total, size_t now)>;

/** @brief Abstract store backend interface */
class IModStoreProvider {
public:
    virtual ~IModStoreProvider() = default;

    /** @brief Unique provider enum ID */
    virtual StoreProviderId id() const = 0;

    /** @brief Stable string identifier ("gamebanana", "github_cheats", "stub") */
    virtual std::string providerKey() const = 0;

    /** @brief Localized label shown in the UI source selector */
    virtual std::string displayName() const = 0;

    /** @brief Whether this provider exposes per-game categories */
    virtual bool supportsCategories() const = 0;

    /** @brief Whether this provider supports sorting (latest/downloads/likes) */
    virtual bool supportsSorting() const = 0;

    /** @brief Whether this provider serves screenshot previews */
    virtual bool supportsScreenshots() const = 0;

    /** @brief Fetch paginated game list for the StoreGameList grid */
    virtual api::game::GameListResult fetchGameList(
        int page,
        int limit,
        const std::string& keyword,
        StoreGameFilter filter,
        const std::vector<uint64_t>& installedTids,
        std::stop_token token) = 0;

    /** @brief Resolve a localized/English game name by Title ID */
    virtual api::game::NameResult fetchGameName(const std::string& tid, std::stop_token token) = 0;

    /** @brief Fetch a game's cover/icon bytes (JPEG/PNG/WebP) */
    virtual api::game::IconResult fetchGameIcon(
        const std::string& gameTid,
        const api::game::IconCacheValidator& validator,
        std::stop_token token) = 0;

    /** @brief Fetch available categories for a game */
    virtual StoreCategoryListResult fetchCategories(
        const std::string& gameTid,
        const std::string& gameNameHint,
        std::stop_token token) = 0;

    /** @brief Fetch paginated mods or cheats for a game */
    virtual api::mod::ModListResult fetchModList(
        const StoreModQuery& query,
        std::stop_token token) = 0;

    /** @brief Fetch full detail (description, screenshots, files) for a mod/cheat */
    virtual api::mod::ModDetailResult fetchModDetail(
        const StoreModDetailRequest& request,
        std::stop_token token) = 0;

    /** @brief Inspect a downloadable file's structure prior to download */
    virtual bool inspectFileStructure(
        api::mod::StoreFileInfo& file,
        std::stop_token token) = 0;

    /** @brief Download a screenshot image to memory (capped in size for Switch RAM safety) */
    virtual api::mod::ScreenshotResult fetchScreenshot(
        const std::string& imageUrl,
        std::stop_token token) = 0;

    /** @brief Stream-download a mod/cheat file directly to destPath on SD card */
    virtual api::ApiResult downloadModFile(
        const api::mod::StoreFileInfo& file,
        const std::string& destPath,
        DownloadProgressCallback progress,
        std::stop_token token) = 0;

    /** @brief Optional batch update check for installed store mods */
    virtual api::mod::ModUpdateCheckResult checkModUpdates(
        const std::string& gameTid,
        const std::string& modsJson,
        std::stop_token token) = 0;

    /** @brief Invalidate in-memory catalog caches so the next request fetches fresh remote updates */
    virtual void refreshCatalog() {}
};
