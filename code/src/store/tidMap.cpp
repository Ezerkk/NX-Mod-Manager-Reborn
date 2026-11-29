/**
 * TidMapCache implementation
 */

#include "store/tidMap.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "utils/fsHelper.hpp"
#include "utils/http.hpp"
#include "yyjson.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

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

bool TidMapCache::parseJsonLocked(const char* data, size_t size) {
    if (!data || size == 0) return false;
    yyjson_doc* doc = yyjson_read(data, size, 0);
    if (!doc) return false;

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* games = root ? yyjson_obj_get(root, "games") : nullptr;
    if (!games || !yyjson_is_obj(games)) {
        yyjson_doc_free(doc);
        return false;
    }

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

        if (m_entries.find(tid) == m_entries.end()) {
            m_order.push_back(tid);
        }
        m_entries[tid] = std::move(entry);
    }

    yyjson_doc_free(doc);
    return !m_entries.empty();
}

void TidMapCache::loadLocalFallbacksLocked() {
    if (m_localLoaded) return;
    m_localLoaded = true;

    // 1. Try local SD cache first
    auto sdData = fs::readFile(config::tidMapCachePath);
    if (!sdData.empty()) {
        if (parseJsonLocked(reinterpret_cast<const char*>(sdData.data()), sdData.size())) {
            return;
        }
    }

    // 2. Fallback to RomFS bundled tid_map.json
    FILE* fp = std::fopen("romfs:/data/tid_map.json", "rb");
    if (!fp) return;
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        long len = std::ftell(fp);
        if (len > 0 && len < 4 * 1024 * 1024 && std::fseek(fp, 0, SEEK_SET) == 0) {
            std::vector<char> buf(static_cast<size_t>(len));
            size_t got = std::fread(buf.data(), 1, buf.size(), fp);
            if (got > 0) parseJsonLocked(buf.data(), got);
        }
    }
    std::fclose(fp);
}

void TidMapCache::ensureLoaded(std::stop_token token) {
    bool shouldFetchRemote = false;
    {
        std::lock_guard lock(m_mutex);
        loadLocalFallbacksLocked();
        if (!m_remoteAttempted) {
            m_remoteAttempted = true;
            shouldFetchRemote = true;
        }
    }

    if (!shouldFetchRemote || token.stop_requested()) return;

    http::Request req;
    req.method = http::Method::Get;
    req.url = config::tidMapUrl;
    req.token = token;
    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || !api::utils::isOk(resp) || resp.body.empty()) return;

    // Validate JSON before saving to SD cache
    std::lock_guard lock(m_mutex);
    if (parseJsonLocked(reinterpret_cast<const char*>(resp.body.data()), resp.body.size())) {
        fs::ensureDir(config::modShopDir);
        fs::writeFile(config::tidMapCachePath, resp.body.data(), resp.body.size());
    }
}

std::optional<TidMapEntry> TidMapCache::findByTid(const std::string& tid) const {
    std::lock_guard lock(m_mutex);
    auto it = m_entries.find(normalizeTid(tid));
    if (it == m_entries.end()) return std::nullopt;
    return it->second;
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
    auto it = m_entries.find(key);
    if (it != m_entries.end()) {
        if (it->second.gamebananaId <= 0) it->second.gamebananaId = gamebananaId;
        if (it->second.name.empty() && !name.empty()) it->second.name = name;
        return;
    }
    m_entries[key] = TidMapEntry{key, name.empty() ? key : name, gamebananaId};
}
