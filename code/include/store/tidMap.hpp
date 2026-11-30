/**
 * TidMapCache - Title ID -> GameBanana Game ID mapping cache
 *
 * Load hierarchy:
 * 1. Remote GitHub JSON (config::tidMapUrl) once per session, persisted to SD cache
 * 2. Local SD cache (config::tidMapCachePath)
 * 3. Bundled RomFS fallback (romfs:/data/tid_map.json)
 */

#pragma once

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

    /** @brief Ensure local/romfs map is loaded, and attempt remote GitHub sync once per session */
    void ensureLoaded(std::stop_token token = {});

    /** @brief Lookup a TID (16-char uppercase hex) in the static or session-resolved map */
    std::optional<TidMapEntry> findByTid(const std::string& tid) const;

    /** @brief Return all curated entries from tid_map.json */
    std::vector<TidMapEntry> allEntries() const;

    /** @brief Cache a runtime-resolved TID -> GameBanana ID mapping in memory for this session */
    void cacheResolved(const std::string& tid, int gamebananaId, const std::string& name);

private:
    TidMapCache() = default;

    bool parseJsonLocked(const char* data, size_t size, int* outVersion = nullptr);
    static int peekJsonVersion(const char* data, size_t size);
    void loadLocalFallbacksLocked();
    static std::string normalizeTid(const std::string& tid);

    mutable std::mutex m_mutex;
    bool m_localLoaded = false;
    bool m_remoteAttempted = false;
    int m_loadedVersion = 0;
    std::unordered_map<std::string, TidMapEntry> m_entries;
    std::vector<std::string> m_order;
};
