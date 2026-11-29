/**
 * StubStoreProvider implementation
 */

#include "store/stubStoreProvider.hpp"
#include "utils/format.hpp"
#include "utils/gameNacp.hpp"

#include <algorithm>
#include <cctype>

namespace {

std::string toLowerCopy(const std::string& input) {
    std::string out = input;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

} // namespace

api::game::GameListResult StubStoreProvider::fetchGameList(
    int page,
    int limit,
    const std::string& keyword,
    StoreGameFilter filter,
    const std::vector<uint64_t>& installedTids,
    std::stop_token token) {
    api::game::GameListResult result;
    if (token.stop_requested()) return result;
    result.success = true;

    if (filter == StoreGameFilter::NotInstalled) {
        return result;
    }

    std::string lowerKw = toLowerCopy(keyword);
    std::vector<api::game::GameList> all;
    for (uint64_t appId : installedTids) {
        if (token.stop_requested()) return {};
        std::string tid = format::appIdHex(appId);
        std::string name = gameNacp::getEnglishName(appId);
        if (name.empty()) name = tid;

        if (!lowerKw.empty()) {
            if (toLowerCopy(name).find(lowerKw) == std::string::npos &&
                toLowerCopy(tid).find(lowerKw) == std::string::npos) {
                continue;
            }
        }

        api::game::GameList item;
        item.gameTid = tid;
        item.gameName = name;
        item.modCount = 0;
        item.installed = true;
        all.push_back(std::move(item));
    }

    result.total = static_cast<int>(all.size());
    int start = (page - 1) * limit;
    if (start < 0) start = 0;
    for (int i = start; i < static_cast<int>(all.size()) && i < start + limit; ++i) {
        result.list.push_back(std::move(all[i]));
    }
    return result;
}

api::game::NameResult StubStoreProvider::fetchGameName(const std::string& tid, std::stop_token) {
    api::game::NameResult result;
    uint64_t appId = format::appIdFromHex(tid);
    if (appId != 0) {
        std::string name = gameNacp::getEnglishName(appId);
        if (!name.empty()) {
            result.success = true;
            result.name = std::move(name);
            return result;
        }
    }
    result.error = "Game not found";
    return result;
}

api::game::IconResult StubStoreProvider::fetchGameIcon(
    const std::string& gameTid,
    const api::game::IconCacheValidator&,
    std::stop_token) {
    api::game::IconResult result;
    uint64_t appId = format::appIdFromHex(gameTid);
    if (appId != 0) {
        auto meta = gameNacp::getGameNACP(appId);
        if (!meta.icon.empty()) {
            result.success = true;
            result.hasData = true;
            result.data = std::move(meta.icon);
        }
    }
    return result;
}

StoreCategoryListResult StubStoreProvider::fetchCategories(
    const std::string&,
    const std::string&,
    std::stop_token) {
    StoreCategoryListResult result;
    result.success = true;
    return result;
}

api::mod::ModListResult StubStoreProvider::fetchModList(
    const StoreModQuery& query,
    std::stop_token) {
    api::mod::ModListResult result;
    result.success = true;
    result.gameTid = query.gameTid;
    result.gameName = query.gameNameHint;
    result.total = 0;
    return result;
}

api::mod::ModDetailResult StubStoreProvider::fetchModDetail(
    const StoreModDetailRequest& request,
    std::stop_token) {
    api::mod::ModDetailResult result;
    result.success = false;
    result.error = "No online store provider configured (" + request.gameTid + ")";
    return result;
}

bool StubStoreProvider::inspectFileStructure(api::mod::StoreFileInfo&, std::stop_token) {
    return false;
}

api::mod::ScreenshotResult StubStoreProvider::fetchScreenshot(const std::string&, std::stop_token) {
    return {};
}

api::ApiResult StubStoreProvider::downloadModFile(
    const api::mod::StoreFileInfo&,
    const std::string&,
    DownloadProgressCallback,
    std::stop_token) {
    return {false, "Stub provider does not support downloads"};
}

api::mod::ModUpdateCheckResult StubStoreProvider::checkModUpdates(
    const std::string&,
    const std::string&,
    std::stop_token) {
    api::mod::ModUpdateCheckResult result;
    result.success = true;
    return result;
}
