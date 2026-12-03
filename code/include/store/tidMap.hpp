/**
 * TidMapCache - Title ID -> GameBanana Game ID mapping cache
 *
 * Load hierarchy:
 * 1. Remote GitHub JSON (config::tidMapUrl) once per session, persisted to SD cache
 * 2. Local SD cache (config::tidMapCachePath)
 * 3. Bundled RomFS fallback (romfs:/data/tid_map.json)
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

struct TidMapEntry {
    std::string tid;
    std::string name;
    int gamebananaId = 0;
};

class TidMapCache {
public:
    static TidMapCache& instance();

    /** @brief Ensure local/romfs map is loaded, and periodically sync remote GitHub tid_map.json (ETag + 15m TTL) */
    void ensureLoaded(std::stop_token token = {});

    /** @brief Force the next ensureLoaded() call to re-check remote GitHub tid_map.json immediately */
    void invalidateRemote();

    /** @brief Lookup a TID (16-char uppercase hex) in the static or session-resolved map */
    std::optional<TidMapEntry> findByTid(const std::string& tid) const;

    /** @brief Return all curated entries from tid_map.json */
    std::vector<TidMapEntry> allEntries() const;

    /** @brief Cache a runtime-resolved TID -> GameBanana ID mapping in memory for this session */
    void cacheResolved(const std::string& tid, int gamebananaId, const std::string& name);

    /** @brief Loaded tid_map.json schema version */
    int loadedVersion() const;

    /** @brief Number of entries currently cached */
    size_t entryCount() const;

private:
    TidMapCache() = default;

    bool parseJsonLocked(const char* data, size_t size, int* outVersion = nullptr);
    static int peekJsonVersion(const char* data, size_t size);
    void loadLocalFallbacksLocked();
    static std::string normalizeTid(const std::string& tid);

    mutable std::mutex m_mutex;
    bool m_localLoaded = false;
    bool m_hasCheckedRemote = false;
    bool m_forceRemoteRefresh = false;
    std::chrono::steady_clock::time_point m_lastRemoteCheck{};
    int m_loadedVersion = 0;
    std::unordered_map<std::string, TidMapEntry> m_entries;
    std::unordered_map<std::string, TidMapEntry> m_runtimeEntries;
    std::vector<std::string> m_order;
};
