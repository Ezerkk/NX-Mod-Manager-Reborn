/**
 * api/mod - Mod store data transfer objects and facade declarations
 */

#pragma once

#include "api/apiResult.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <stop_token>
#include <string>
#include <vector>

namespace api::mod {

/** @brief Pre-download Switch compatibility classification */
enum class StoreFileCompat {
    Unknown = 0,     // Archive file list unavailable or not yet inspected
    Compatible,      // Native Switch LayeredFS / ARCropolis / Atmosphere cheat layout
    AutoAdapt,       // Switch mod missing romfs/ or UE4 ~mods/ wrapper (auto-adapted on install)
    Incompatible,    // PC-only (.exe/.dll/WindowsNoEditor), README-only, or unrecognized layout
};

/** @brief Downloadable file entry attached to a store mod/cheat */
struct StoreFileInfo {
    std::string fileId;           // Provider-specific file ID (e.g., GameBanana File ID or GitHub path)
    std::string fileName;         // Original filename (e.g., mod.zip, mod.rar, A1B2C3D4.txt)
    std::string downloadUrl;      // Direct HTTPS download URL
    std::string gameTidHint;      // Owning Switch Title ID (for game-specific compatibility inspection)
    int64_t fileSize = 0;         // File size in bytes (0 if unknown)
    std::string checksum;         // MD5/SHA/CRC checksum if provided by source
    std::string dateAdded;        // Upload timestamp (ISO 8601 or YYYY-MM-DD HH:MM:SS)
    std::string description;      // File-level description or notes
    bool isRawCheatTxt = false;   // True for direct Atmosphere cheat .txt files (GitHub Cheats)
    bool isCheatPack = false;     // True for multi-Build-ID cheat packs written directly into cheats/
    bool isRawPchtxt = false;     // True for direct .pchtxt patch files (auto-converted to IPS on install)
    bool isRawIps = false;        // True for direct .ips patch files (wrapped into exefs_patches/ on install)
    bool isArchived = false;      // Superseded by a newer upload (GameBanana keeps old files listed)
    std::string buildId;          // Build ID for cheat .txt files (16 hex chars)
    std::vector<std::string> multiPartUrls; // Ordered URLs for multi-volume archives (.part01.rar, .part02.rar, ...)

    // Pre-download compatibility inspection flags (populated from archive file tree)
    bool structureChecked = false;
    StoreFileCompat compatibility = StoreFileCompat::Unknown;
    bool hasRomfs = false;
    bool hasExefs = false;
    bool hasExefsPatches = false;
    bool hasCheats = false;
    bool hasArcropolis = false;
    bool hasPchtxt = false;
    bool hasUnrealPak = false;
    bool hasBareRomfs = false;
    bool hasLooseUiIcons = false;
    bool hasPcFiles = false;
    bool hasPcModManagerPkg = false; // BCML (.bnp), UKMM (manifest.yml+meta.yml), or TKMM (.tkcl)
    std::string compatibilitySummary;
};

/** @brief Single entry in the store mod listing */
struct ModList {
    int modId = 0;                // Numeric ID (or hash for string-keyed providers)
    std::string externalId;       // Provider-native ID (e.g., GameBanana mod ID or GitHub TID/path)
    std::string providerKey;      // Owning provider key ("gamebanana", "github_cheats", "stub")
    std::string modName;          // Mod display name
    std::string modType;          // Mapped local mod type ("performance", "graphics", "skin", "cheat", "other", ...)
    std::string categoryName;     // Raw provider category label
    std::string modVersion;       // Mod version
    std::string gameVersion;      // Compatible game version (or build/category info)
    std::string author;           // Author display name
    std::string authorLink;       // Author or mod profile URL
    int downloadCount = 0;        // Download count
    int likeCount = 0;            // Like count (read-only)
    int dislikeCount = 0;         // Kept at 0 for providers without dislikes
    std::string uploadTime;       // Upload/update time
    std::string fileCrc32;        // Checksum for local update comparison
    bool downloaded = false;      // Filled locally by StoreModList
    bool hasUpdate = false;       // Filled locally by StoreModList
    bool isPending = true;        // Skeleton placeholder state
};

/** @brief Paginated mod list result */
struct ModListResult : api::ApiResult {
    std::string gameTid;
    std::string gameName;
    int total = 0;
    bool hasExplicitMore = false;
    bool hasMore = false;
    std::vector<ModList> list;
};

/** @brief Detailed information for a single store mod */
struct ModDetail {
    int modId = 0;
    std::string externalId;
    std::string providerKey;
    std::string gameTid;
    std::string gameName;
    std::string gameNameEn;
    std::string modName;
    std::string modType;
    std::string categoryName;
    std::string modVersion;
    std::string gameVersion;
    std::string author;
    std::string authorLink;
    std::string profileUrl;
    std::string description;
    int64_t fileSize = 0;
    std::string uploadTime;
    std::string latestUpdateTime;   // When the author last posted an update (may be newer than every file)
    bool filesBehindUpdate = false; // Last update posted >1 day after the newest downloadable file (files hosted elsewhere)
    int downloadCount = 0;
    int likeCount = 0;
    int dislikeCount = 0;
    bool downloaded = false;
    bool hasUpdate = false;
    bool installed = false;
    std::string fileCrc32;
    std::string changelog;
    std::vector<std::string> screenshotUrls; // Preview image URLs (capped for RAM safety)
    std::vector<StoreFileInfo> files;        // Downloadable files attached to this mod
};

/** @brief Result for fetching mod details */
struct ModDetailResult : api::ApiResult {
    ModDetail detail;
};

/** @brief Result for checking updates of installed store mods */
struct ModUpdateCheckResult : api::ApiResult {
    std::vector<int> updatedModIds;
};

/** @brief Result for fetching a mod screenshot */
struct ScreenshotResult : api::ApiResult {
    std::vector<uint8_t> data; // Raw JPEG/PNG/WebP bytes
};

/**
 * @brief Check whether any installed store mods have updates, asking each mod's own provider
 * @param modsByProvider providerKey -> JSON {"<modId>":"<fingerprint>",...}
 */
ModUpdateCheckResult checkModUpdates(const std::string& gameTid, const std::map<std::string, std::string>& modsByProvider, std::stop_token token = {});

/** @brief Parse the {"<modId>":"<fingerprint>"} JSON handed to IModStoreProvider::checkModUpdates */
std::map<int, std::string> parseUpdateCheckJson(const std::string& modsJson);

/**
 * @brief Whether a downloaded mod is outdated compared with its current store page
 * @param savedFingerprint Fingerprint stored when the mod was downloaded
 */
bool isOutdated(const ModDetail& detail, const std::string& savedFingerprint);

/** @brief Fingerprint to store for the file the user picked */
std::string fileFingerprint(const ModDetail& detail, size_t fileIndex);

} // namespace api::mod
