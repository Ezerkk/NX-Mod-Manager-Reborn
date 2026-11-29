/**
 * api/game - Game data transfer objects and provider-backed lookup facade
 */

#pragma once

#include "api/apiResult.hpp"

#include <cstdint>
#include <stop_token>
#include <string>
#include <vector>

namespace api::game {

/** @brief Game name query result */
struct NameResult : api::ApiResult {
    std::string name;
};

/** @brief Resolve a game title by Title ID via the active store provider */
NameResult fetchName(const std::string& tid, std::stop_token token = {});

/** @brief Single game entry in the store game catalog */
struct GameList {
    std::string gameTid;    // 16-char uppercase Title ID
    std::string gameName;   // Display name
    int modCount = 0;       // Mod/cheat count (0 if unknown until opened)
    std::string lastUpdate; // Last update timestamp or source hint
    std::string iconKey;    // TextureCache key
    bool installed = false; // Installed locally on this Switch
    bool isPending = true;  // Skeleton placeholder
    bool isLoading = false; // Icon load in progress
};

/** @brief Paginated game list result */
struct GameListResult : api::ApiResult {
    int total = 0;
    std::vector<GameList> list;
};

/** @brief Cached icon validator metadata */
struct IconCacheValidator {
    bool hasLocalFile = false;
    std::string etag;
    std::string lastModified;
};

/** @brief Icon download result (JPEG/PNG/WebP bytes) */
struct IconResult : api::ApiResult {
    bool notModified = false;
    bool hasData = false;
    std::vector<uint8_t> data;
    std::string etag;
    std::string lastModified;
};

} // namespace api::game
