/**
 * TidMapCache implementation
 */

#include "store/tidMap.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "utils/appLog.hpp"
#include "utils/fsHelper.hpp"
#include "utils/http.hpp"
#include "yyjson.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace {

constexpr auto REMOTE_SYNC_INTERVAL = std::chrono::minutes(15);

std::string trimCopy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

std::string getRespHeader(const http::Response& resp, const char* lowerName) {
    for (const auto& h : resp.headers) {
        std::string key = h.name;
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (key == lowerName) return trimCopy(h.value);
    }
    return "";
}

} // namespace

TidMapCache& TidMapCache::instance() {
    static TidMapCache cache;
    return cache;
}

std::string TidMapCache::normalizeTid(const std::string& tid) {
    std::string out = tid;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return out;
}

int TidMapCache::peekJsonVersion(const char* data, size_t size) {
    if (!data || size == 0) return 0;
    yyjson_doc* doc = yyjson_read(data, size, 0);
    if (!doc) return 0;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* ver = root ? yyjson_obj_get(root, "version") : nullptr;
    int v = (ver && yyjson_is_int(ver)) ? static_cast<int>(yyjson_get_sint(ver)) : 0;
    yyjson_doc_free(doc);
    return v;
}

bool TidMapCache::parseJsonLocked(const char* data, size_t size, int* outVersion) {
    if (!data || size == 0) return false;
    yyjson_doc* doc = yyjson_read(data, size, 0);
    if (!doc) return false;

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* games = root ? yyjson_obj_get(root, "games") : nullptr;
    if (!games || !yyjson_is_obj(games)) {
        yyjson_doc_free(doc);
        return false;
    }

    yyjson_val* verVal = yyjson_obj_get(root, "version");
    int version = (verVal && yyjson_is_int(verVal)) ? static_cast<int>(yyjson_get_sint(verVal)) : 0;
    if (outVersion) *outVersion = version;

    std::unordered_map<std::string, TidMapEntry> parsedEntries;
    std::vector<std::string> parsedOrder;

    size_t idx, max;
    yyjson_val* key;
    yyjson_val* val;
    yyjson_obj_foreach(games, idx, max, key, val) {
        const char* tidRaw = yyjson_get_str(key);
        if (!tidRaw || !yyjson_is_obj(val)) continue;

        std::string tid = normalizeTid(tidRaw);
        yyjson_val* nameVal = yyjson_obj_get(val, "name");
        yyjson_val* gbIdVal = yyjson_obj_get(val, "gamebananaId");

        TidMapEntry entry;
        entry.tid = tid;
        entry.name = (nameVal && yyjson_get_str(nameVal)) ? yyjson_get_str(nameVal) : tid;
        entry.gamebananaId = gbIdVal ? static_cast<int>(yyjson_get_int(gbIdVal)) : 0;

        if (parsedEntries.find(tid) == parsedEntries.end()) {
            parsedOrder.push_back(tid);
        }
        parsedEntries[tid] = std::move(entry);
    }

    yyjson_doc_free(doc);
    if (parsedEntries.empty()) return false;

    // Replace curated map atomically so removed/corrected TIDs from older versions never linger
    m_entries = std::move(parsedEntries);
    m_order = std::move(parsedOrder);
    if (version > m_loadedVersion) {
        m_loadedVersion = version;
    }
    return true;
}

void TidMapCache::loadLocalFallbacksLocked() {
    if (m_localLoaded) return;
    m_localLoaded = true;

    // 1. Always load bundled RomFS tid_map.json first as a verified baseline
    int romfsVersion = 0;
    FILE* fp = std::fopen("romfs:/data/tid_map.json", "rb");
    if (fp) {
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            long len = std::ftell(fp);
            if (len > 0 && len < 4 * 1024 * 1024 && std::fseek(fp, 0, SEEK_SET) == 0) {
                std::vector<char> buf(static_cast<size_t>(len));
                size_t got = std::fread(buf.data(), 1, buf.size(), fp);
                if (got > 0) parseJsonLocked(buf.data(), got, &romfsVersion);
            }
        }
        std::fclose(fp);
    }

    // 2. Overlay local SD cache only if its schema version is >= bundled RomFS version
    auto sdData = fs::readFile(config::tidMapCachePath);
    if (!sdData.empty()) {
        int sdVersion = peekJsonVersion(reinterpret_cast<const char*>(sdData.data()), sdData.size());
        if (sdVersion >= romfsVersion) {
            parseJsonLocked(reinterpret_cast<const char*>(sdData.data()), sdData.size());
        }
    }
}

void TidMapCache::invalidateRemote() {
    std::lock_guard lock(m_mutex);
    m_forceRemoteRefresh = true;
    m_runtimeEntries.clear();
}

int TidMapCache::loadedVersion() const {
    std::lock_guard lock(m_mutex);
    return m_loadedVersion;
}

size_t TidMapCache::entryCount() const {
    std::lock_guard lock(m_mutex);
    return m_entries.size();
}

void TidMapCache::ensureLoaded(std::stop_token token) {
    bool shouldFetchRemote = false;
    bool forceRefresh = false;
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(m_mutex);
        loadLocalFallbacksLocked();
        if (m_forceRemoteRefresh || !m_hasCheckedRemote || (now - m_lastRemoteCheck) >= REMOTE_SYNC_INTERVAL) {
            shouldFetchRemote = true;
            forceRefresh = m_forceRemoteRefresh;
            m_hasCheckedRemote = true;
            m_forceRemoteRefresh = false;
            m_lastRemoteCheck = now;
        }
    }

    if (!shouldFetchRemote || token.stop_requested()) return;

    http::Request req;
    req.method = http::Method::Get;
    req.url = config::tidMapUrl;
    req.token = token;

    if (!forceRefresh && fs::fileExists(config::tidMapCachePath)) {
        auto etagBytes = fs::readFile(config::tidMapEtagPath);
        if (!etagBytes.empty()) {
            std::string etag = trimCopy(std::string(reinterpret_cast<const char*>(etagBytes.data()), etagBytes.size()));
            if (!etag.empty()) {
                req.headers.push_back({"If-None-Match", etag});
            }
        }
    }

    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || resp.cancelled) {
        // Restore check state if cancelled before completing
        std::lock_guard lock(m_mutex);
        if (forceRefresh) m_forceRemoteRefresh = true;
        return;
    }

    if (resp.statusCode == 304) {
        appLog::info("TidMap", "Remote tid_map.json up to date (HTTP 304)");
        return;
    }

    if (!api::utils::isOk(resp) || resp.body.empty()) {
        appLog::warn("TidMap", "Remote tid_map.json fetch failed (HTTP " + std::to_string(resp.statusCode) + ")");
        // Allow retry after 60s instead of locking out for the full 15-minute refresh interval
        std::lock_guard lock(m_mutex);
        m_lastRemoteCheck = std::chrono::steady_clock::now() - REMOTE_SYNC_INTERVAL + std::chrono::seconds(60);
        return;
    }

    // Validate JSON and apply if remote version >= current loaded version
    std::lock_guard lock(m_mutex);
    int remoteVersion = peekJsonVersion(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
    if (remoteVersion >= m_loadedVersion &&
        parseJsonLocked(reinterpret_cast<const char*>(resp.body.data()), resp.body.size())) {
        fs::ensureDir(config::modShopDir);
        fs::writeFile(config::tidMapCachePath, resp.body.data(), resp.body.size());
        std::string newEtag = getRespHeader(resp, "etag");
        if (!newEtag.empty()) {
            fs::writeFile(config::tidMapEtagPath, newEtag.data(), newEtag.size());
        }
        appLog::info("TidMap", "Updated tid_map.json to v" + std::to_string(m_loadedVersion) +
                               " (" + std::to_string(m_entries.size()) + " entries)");
    }
}

std::optional<TidMapEntry> TidMapCache::findByTid(const std::string& tid) const {
    std::lock_guard lock(m_mutex);
    std::string key = normalizeTid(tid);
    auto it = m_entries.find(key);
    if (it != m_entries.end()) return it->second;
    auto rit = m_runtimeEntries.find(key);
    if (rit != m_runtimeEntries.end()) return rit->second;
    return std::nullopt;
}

std::vector<TidMapEntry> TidMapCache::allEntries() const {
    std::lock_guard lock(m_mutex);
    std::vector<TidMapEntry> out;
    out.reserve(m_order.size());
    for (const auto& tid : m_order) {
        auto it = m_entries.find(tid);
        if (it != m_entries.end()) out.push_back(it->second);
    }
    return out;
}

void TidMapCache::cacheResolved(const std::string& tid, int gamebananaId, const std::string& name) {
    if (tid.empty() || gamebananaId <= 0) return;
    std::lock_guard lock(m_mutex);
    std::string key = normalizeTid(tid);
    m_runtimeEntries[key] = TidMapEntry{key, name.empty() ? key : name, gamebananaId};
}
