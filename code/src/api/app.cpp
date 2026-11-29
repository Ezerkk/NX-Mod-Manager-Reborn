/**
 * api/app - App update & version history via GitHub Releases API
 */

#include "api/app.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "utils/http.hpp"
#include "yyjson.h"

#include <mutex>
#include <string>
#include <utility>

namespace api::app {

namespace {

std::mutex g_assetUrlMutex;
std::string g_latestNroUrl;

std::string jsonStr(yyjson_val* obj, const char* key) {
    if (!obj || !yyjson_is_obj(obj)) return "";
    yyjson_val* v = yyjson_obj_get(obj, key);
    const char* s = v ? yyjson_get_str(v) : nullptr;
    return s ? std::string(s) : "";
}

bool jsonBool(yyjson_val* obj, const char* key) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val* v = yyjson_obj_get(obj, key);
    return v ? yyjson_get_bool(v) : false;
}

std::string findNroAssetUrl(yyjson_val* releaseObj) {
    yyjson_val* assets = yyjson_obj_get(releaseObj, "assets");
    if (!assets || !yyjson_is_arr(assets)) return "";
    size_t idx, max;
    yyjson_val* asset;
    yyjson_arr_foreach(assets, idx, max, asset) {
        std::string name = jsonStr(asset, "name");
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".nro") == 0) {
            std::string dl = jsonStr(asset, "browser_download_url");
            if (!dl.empty()) return dl;
        }
    }
    return "";
}

http::Request makeGithubRequest(const std::string& url, std::stop_token token) {
    http::Request req;
    req.method = http::Method::Get;
    req.url = url;
    req.token = token;
    api::utils::addHeader(req.headers, "Accept", "application/vnd.github+json");
    return req;
}

} // namespace

LatestResult fetchLatest(std::stop_token token) {
    auto req = makeGithubRequest(std::string(config::githubReleasesApiUrl) + "/latest", token);
    auto resp = http::requestToMemory(req);
    if (!api::utils::isOk(resp)) return {false, api::utils::responseErrorMessage(resp)};

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) return {false, api::utils::getParseErrorMessage()};
    yyjson_val* root = yyjson_doc_get_root(doc);

    LatestResult result;
    std::string tag = jsonStr(root, "tag_name");
    if (tag.empty()) {
        yyjson_doc_free(doc);
        return {false, api::utils::getParseErrorMessage()};
    }

    result.success = true;
    result.tagName = std::move(tag);
    result.publishTime = jsonStr(root, "published_at");
    std::string body = jsonStr(root, "body");
    result.releaseNotesEn = body;
    result.releaseNotesZh = std::move(body);

    std::string assetUrl = findNroAssetUrl(root);
    if (!assetUrl.empty()) {
        std::lock_guard lock(g_assetUrlMutex);
        g_latestNroUrl = std::move(assetUrl);
    }

    yyjson_doc_free(doc);
    return result;
}

VersionHistoryResult fetchVersionHistory(std::stop_token token) {
    auto req = makeGithubRequest(std::string(config::githubReleasesApiUrl) + "?per_page=20", token);
    auto resp = http::requestToMemory(req);
    if (!api::utils::isOk(resp)) return {false, api::utils::responseErrorMessage(resp)};

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) return {false, api::utils::getParseErrorMessage()};
    yyjson_val* root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return {false, api::utils::getParseErrorMessage()};
    }

    VersionHistoryResult result;
    result.success = true;
    size_t idx, max;
    yyjson_val* item;
    yyjson_arr_foreach(root, idx, max, item) {
        if (jsonBool(item, "draft")) continue;
        VersionHistoryItem v;
        v.tagName = jsonStr(item, "tag_name");
        v.publishTime = jsonStr(item, "published_at");
        std::string body = jsonStr(item, "body");
        v.releaseNotesEn = body;
        v.releaseNotesZh = std::move(body);
        if (!v.tagName.empty()) result.list.push_back(std::move(v));
    }

    yyjson_doc_free(doc);
    return result;
}

api::ApiResult download(const std::string& path, std::function<bool(size_t total, size_t now)> progress, std::stop_token token) {
    std::string url;
    {
        std::lock_guard lock(g_assetUrlMutex);
        url = g_latestNroUrl;
    }
    if (url.empty()) {
        auto latest = fetchLatest(token);
        if (!latest.success) return {false, latest.error};
        std::lock_guard lock(g_assetUrlMutex);
        url = g_latestNroUrl;
    }
    if (url.empty()) {
        url = std::string(config::projectGithubUrl) + "/releases/latest/download/NX-Mod-Manager-Reborn.nro";
    }

    auto resp = api::utils::downloadToFile(url, path, progress, token);
    if (api::utils::isOk(resp)) return {true, ""};
    return {false, api::utils::responseErrorMessage(resp)};
}

} // namespace api::app
