/**
 * api/app - App update & version history via GitHub Releases API
 *
 * Uses ETag (If-None-Match) + SD disk cache (0 quota on HTTP 304) and a
 * zero-rate-limit github.com/releases/latest HEAD redirect fallback so update
 * checks stay reliable even under shared ISP/CGNAT GitHub API rate limits.
 */

#include "api/app.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "utils/appLog.hpp"
#include "utils/fsHelper.hpp"
#include "utils/http.hpp"
#include "yyjson.h"

#include <cctype>
#include <mutex>
#include <string>
#include <utility>

namespace api::app {

namespace {

std::mutex g_assetUrlMutex;
std::string g_latestNroUrl;

std::string latestCachePath() { return std::string(config::appUpdateDir) + "latest_release.json"; }
std::string latestEtagPath()  { return std::string(config::appUpdateDir) + "latest_release.etag"; }
std::string historyCachePath() { return std::string(config::appUpdateDir) + "releases_history.json"; }
std::string historyEtagPath()  { return std::string(config::appUpdateDir) + "releases_history.etag"; }

std::string trimCopy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string findHeader(const http::Response& resp, const char* lowerName) {
    for (const auto& h : resp.headers) {
        if (h.name == lowerName) return trimCopy(h.value);
    }
    return "";
}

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

http::Request makeGithubRequest(const std::string& url, std::stop_token token, const std::string& etag = "") {
    http::Request req;
    req.method = http::Method::Get;
    req.url = url;
    req.token = token;
    api::utils::addHeader(req.headers, "Accept", "application/vnd.github+json");
    if (!etag.empty()) {
        api::utils::addHeader(req.headers, "If-None-Match", etag);
    }
    return req;
}

std::string readCachedEtag(const std::string& etagFile, const std::string& jsonFile) {
    if (!fs::fileExists(jsonFile)) return "";
    auto bytes = fs::readFile(etagFile);
    if (bytes.empty()) return "";
    return trimCopy(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

void writeCacheFiles(const std::string& jsonFile, const std::string& etagFile, const std::vector<uint8_t>& body, const std::string& etag) {
    if (body.empty()) return;
    fs::ensureDir(config::appUpdateDir);
    fs::writeFile(jsonFile, body.data(), body.size());
    if (!etag.empty()) {
        fs::writeFile(etagFile, etag.data(), etag.size());
    }
}

bool parseLatestJson(const uint8_t* data, size_t size, LatestResult& out) {
    if (!data || size == 0) return false;
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(data), size, 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);

    std::string tag = jsonStr(root, "tag_name");
    if (tag.empty()) {
        yyjson_doc_free(doc);
        return false;
    }

    out.success = true;
    out.tagName = std::move(tag);
    out.publishTime = jsonStr(root, "published_at");
    std::string body = jsonStr(root, "body");
    out.releaseNotesEn = body;
    out.releaseNotesZh = std::move(body);

    std::string assetUrl = findNroAssetUrl(root);
    if (!assetUrl.empty()) {
        std::lock_guard lock(g_assetUrlMutex);
        g_latestNroUrl = std::move(assetUrl);
    }

    yyjson_doc_free(doc);
    return true;
}

bool parseHistoryJson(const uint8_t* data, size_t size, VersionHistoryResult& out) {
    if (!data || size == 0) return false;
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(data), size, 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return false;
    }

    out.success = true;
    out.list.clear();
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
        if (!v.tagName.empty()) out.list.push_back(std::move(v));
    }

    yyjson_doc_free(doc);
    return true;
}

/**
 * @brief Zero-rate-limit fallback: resolve latest release tag from github.com/releases/latest
 *        HTTP 302 Location header (.../releases/tag/vX.Y.Z) without consuming api.github.com quota.
 */
std::string fetchLatestTagViaRedirect(std::stop_token token) {
    http::Request req;
    req.method = http::Method::Head;
    req.url = std::string(config::projectGithubUrl) + "/releases/latest";
    req.token = token;
    req.followRedirects = false;

    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || resp.cancelled || resp.networkCode != 0) return "";
    if (resp.statusCode < 300 || resp.statusCode >= 400) return "";

    std::string loc = findHeader(resp, "location");
    static constexpr const char* kTagMarker = "/releases/tag/";
    size_t pos = loc.find(kTagMarker);
    if (pos == std::string::npos) return "";

    std::string tag = loc.substr(pos + std::char_traits<char>::length(kTagMarker));
    size_t cut = tag.find_first_of("?#/");
    if (cut != std::string::npos) tag.resize(cut);
    return trimCopy(tag);
}

} // namespace

LatestResult fetchLatest(std::stop_token token) {
    const std::string cacheFile = latestCachePath();
    const std::string etagFile = latestEtagPath();
    std::string cachedEtag = readCachedEtag(etagFile, cacheFile);

    auto req = makeGithubRequest(std::string(config::githubReleasesApiUrl) + "/latest", token, cachedEtag);
    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || resp.cancelled) return {false, ""};

    if (api::utils::isOk(resp) && !resp.body.empty()) {
        LatestResult result;
        if (!parseLatestJson(resp.body.data(), resp.body.size(), result)) {
            return {false, api::utils::getParseErrorMessage()};
        }
        writeCacheFiles(cacheFile, etagFile, resp.body, findHeader(resp, "etag"));
        return result;
    }

    if (resp.statusCode == 304) {
        auto cachedBytes = fs::readFile(cacheFile);
        LatestResult cachedResult;
        if (parseLatestJson(cachedBytes.data(), cachedBytes.size(), cachedResult)) {
            appLog::info("Updater", "Latest release up to date via ETag cache (HTTP 304): " + cachedResult.tagName);
            return cachedResult;
        }
    }

    // Fallback on GitHub API rate limit (HTTP 403/429) or API outage: use github.com HEAD redirect (0 API quota)
    if (resp.statusCode == 403 || resp.statusCode == 429 || resp.statusCode >= 500) {
        std::string redirectTag = fetchLatestTagViaRedirect(token);
        if (token.stop_requested()) return {false, ""};
        if (!redirectTag.empty()) {
            // If SD cache already matches the live tag, return cached metadata (notes + publish time)
            auto cachedBytes = fs::readFile(cacheFile);
            LatestResult cachedResult;
            if (parseLatestJson(cachedBytes.data(), cachedBytes.size(), cachedResult) &&
                cachedResult.tagName == redirectTag) {
                appLog::info("Updater", "GitHub API HTTP " + std::to_string(resp.statusCode) +
                             " -> verified latest release via redirect + SD cache: " + redirectTag);
                return cachedResult;
            }

            // Live tag is newer than cache (or no cache yet): build direct asset URL for download
            LatestResult fallback;
            fallback.success = true;
            fallback.tagName = redirectTag;
            {
                std::lock_guard lock(g_assetUrlMutex);
                g_latestNroUrl = std::string(config::projectGithubUrl) + "/releases/download/" +
                                 redirectTag + "/NX-Mod-Manager-Reborn.nro";
            }
            appLog::info("Updater", "GitHub API HTTP " + std::to_string(resp.statusCode) +
                         " -> resolved latest release via zero-quota redirect: " + redirectTag);
            return fallback;
        }

        // If redirect also failed during rate limit, serve last known cached metadata if available
        auto cachedBytes = fs::readFile(cacheFile);
        LatestResult cachedResult;
        if (parseLatestJson(cachedBytes.data(), cachedBytes.size(), cachedResult)) {
            appLog::warn("Updater", "GitHub API rate-limited (HTTP " + std::to_string(resp.statusCode) +
                         "); using SD cache: " + cachedResult.tagName);
            return cachedResult;
        }
    }

    return {false, api::utils::responseErrorMessage(resp)};
}

VersionHistoryResult fetchVersionHistory(std::stop_token token) {
    const std::string cacheFile = historyCachePath();
    const std::string etagFile = historyEtagPath();
    std::string cachedEtag = readCachedEtag(etagFile, cacheFile);

    auto req = makeGithubRequest(std::string(config::githubReleasesApiUrl) + "?per_page=20", token, cachedEtag);
    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || resp.cancelled) return {false, ""};

    if (api::utils::isOk(resp) && !resp.body.empty()) {
        VersionHistoryResult result;
        if (!parseHistoryJson(resp.body.data(), resp.body.size(), result)) {
            return {false, api::utils::getParseErrorMessage()};
        }
        writeCacheFiles(cacheFile, etagFile, resp.body, findHeader(resp, "etag"));
        return result;
    }

    if (resp.statusCode == 304 || resp.statusCode == 403 || resp.statusCode == 429) {
        auto cachedBytes = fs::readFile(cacheFile);
        VersionHistoryResult cachedResult;
        if (parseHistoryJson(cachedBytes.data(), cachedBytes.size(), cachedResult)) {
            appLog::info("Updater", "Version history served from SD cache (HTTP " + std::to_string(resp.statusCode) + ")");
            return cachedResult;
        }
    }

    return {false, api::utils::responseErrorMessage(resp)};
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
