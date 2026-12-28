/**
 * api/mod - Provider-backed mod update check facade
 */

#include "api/mod.hpp"
#include "store/storeProviderRegistry.hpp"
#include "yyjson.h"

#include <algorithm>
#include <cstdlib>

namespace api::mod {

namespace {

// GameBanana publishes one MD5 per file; its first 8 chars are what modInfo.json has always stored
constexpr const char* kPerFileProvider = "gamebanana";
constexpr size_t kChecksumPrefix = 8;

} // namespace

ModUpdateCheckResult checkModUpdates(const std::string& gameTid, const std::map<std::string, std::string>& modsByProvider, std::stop_token token) {
    ModUpdateCheckResult merged;
    for (const auto& [key, modsJson] : modsByProvider) {
        if (token.stop_requested()) return merged;
        auto provider = StoreProviderRegistry::instance().providerByKey(key);
        if (!provider || provider->providerKey() != key) continue;
        auto result = provider->checkModUpdates(gameTid, modsJson, token);
        if (!result.success) continue;
        merged.success = true;
        merged.updatedModIds.insert(merged.updatedModIds.end(), result.updatedModIds.begin(), result.updatedModIds.end());
    }
    return merged;
}

std::map<int, std::string> parseUpdateCheckJson(const std::string& modsJson) {
    std::map<int, std::string> out;
    yyjson_doc* doc = yyjson_read(modsJson.data(), modsJson.size(), 0);
    if (!doc) return out;
    yyjson_val* root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_obj(root)) {
        yyjson_val* k = nullptr;
        yyjson_val* v = nullptr;
        size_t idx = 0, max = 0;
        yyjson_obj_foreach(root, idx, max, k, v) {
            const char* ks = yyjson_get_str(k);
            const char* vs = yyjson_get_str(v);
            int id = ks ? std::atoi(ks) : 0;
            if (id > 0 && vs && *vs) out[id] = vs;
        }
    }
    yyjson_doc_free(doc);
    return out;
}

std::string fileFingerprint(const ModDetail& detail, size_t fileIndex) {
    if (detail.providerKey == kPerFileProvider && fileIndex < detail.files.size() && !detail.files[fileIndex].checksum.empty()) {
        return detail.files[fileIndex].checksum.substr(0, kChecksumPrefix);
    }
    return detail.fileCrc32;
}

bool isOutdated(const ModDetail& detail, const std::string& savedFingerprint) {
    if (savedFingerprint.empty()) return false;
    if (detail.providerKey != kPerFileProvider) return !detail.fileCrc32.empty() && savedFingerprint != detail.fileCrc32;

    // Several files per mod: up to date as long as the downloaded one is still among the current files
    bool anyCurrent = false;
    for (size_t i = 0; i < detail.files.size(); ++i) {
        if (detail.files[i].isArchived || detail.files[i].checksum.empty()) continue;
        anyCurrent = true;
        if (fileFingerprint(detail, i) == savedFingerprint) return false;
    }
    return anyCurrent;
}

} // namespace api::mod
