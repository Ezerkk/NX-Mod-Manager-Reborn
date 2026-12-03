/**
 * GitHubCheatsProvider - Clean-room GitHub Switch Cheats provider implementation (GPL-2.0)
 *
 * Defaults to CostelaCNX/switch-cheats-db (maintained by CostelaBR with daily automated
 * updates combining HamletDuFromage, CheatSlips, GBAtemp, and NX-60FPS-RES-GFX-Cheats).
 * Uses raw.githubusercontent.com CDN (no GitHub REST API 60/hr rate limit for standard
 * switch-cheats-db lookups) with yyjson, zero C++ exceptions, and strict RAM caps for
 * Nintendo Switch Full-RAM and Applet Mode stability.
 */

#include "store/githubCheatsProvider.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "common/settings.hpp"
#include "store/tidMap.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/gameNacp.hpp"
#include "utils/http.hpp"
#include "utils/textClean.hpp"
#include "yyjson.h"

#include <algorithm>
#include <borealis/core/i18n.hpp>
#include <cctype>
#include <cstdio>
#include <map>
#include <unordered_set>

namespace {

constexpr size_t MAX_CHEAT_JSON_BYTES = 6 * 1024 * 1024;   // 6 MB RAM cap (covers 4.3 MB Animal Crossing JSON)
constexpr size_t MAX_CACHE_TOTAL_BYTES = 10 * 1024 * 1024; // 10 MB total cache cap (safe for Full-RAM & Applet Mode)
constexpr size_t MAX_CACHE_ENTRIES = 20;                   // Fits versions + cheat dirs across primary + mirror DBs
constexpr auto CHEAT_CACHE_TTL = std::chrono::minutes(10); // Auto-expire cached cheat JSONs after 10 min
constexpr size_t MAX_PREVIEW_CHEAT_TITLES = 60;

std::string toUpperCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return out;
}

std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string foldForSearch(const std::string& s) {
    std::string ascii = textClean::sanitizeFat32Name(s, 0, true, false);
    if (ascii.empty()) return toLowerCopy(s);
    return toLowerCopy(ascii);
}

uint32_t fnv1a32(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

int stableCheatModId(const std::string& externalId) {
    uint32_t h = fnv1a32("ghcheat:" + externalId) & 0x7FFFFFFFu;
    return h == 0 ? 1 : static_cast<int>(h);
}

std::string hexHash8(const std::string& s) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", fnv1a32(s));
    return std::string(buf);
}

/**
 * @brief Validate and normalize a Build ID key from switch-cheats-db JSON.
 * Accepts standard 16-hex Build IDs AND full 64-hex (32-byte) NSO module_ids
 * (Atmosphere dmnt:cht uses the first 8 bytes = first 16 hex characters).
 * Rejects bogus keys equal to the game's own Title ID.
 */
std::string normalizeBuildIdKey(const std::string& rawKey, const std::string& tidUpper = "") {
    if (rawKey.size() != 16 && rawKey.size() != 64) return {};
    for (char c : rawKey) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return {};
    }
    std::string bidUpper = toUpperCopy(rawKey.substr(0, 16));
    if (!tidUpper.empty() && bidUpper == tidUpper) return {};
    return bidUpper;
}

bool isValidSourceDir(const std::string& dir) {
    return dir == "cheats" || dir == "cheats_gfx" || dir == "cheats_gbatemp";
}

const char* sourceDirPrefix(const std::string& dir) {
    if (dir == "cheats_gfx") return "[60FPS/GFX] ";
    if (dir == "cheats_gbatemp") return "[GBAtemp] ";
    return "[Cheats] ";
}

const char* sourceDirCategory(const std::string& dir) {
    if (dir == "cheats_gfx") return "60FPS / Graphics";
    if (dir == "cheats_gbatemp") return "GBAtemp Cheats";
    return "Gameplay Cheats";
}

struct ParsedExternalId {
    bool valid = false;
    bool isRawTxt = false;
    bool isAllPack = false;
    std::string sourceDir; // "cheats", "cheats_gfx", or "cheats_gbatemp"
    std::string tidUpper;
    std::string buildId;
    std::string rawUrl;
};

ParsedExternalId parseExternalId(const std::string& ext) {
    ParsedExternalId out;
    size_t p1 = ext.find('|');
    if (p1 == std::string::npos) return out;

    std::string kind = ext.substr(0, p1);
    if (kind == "all") {
        out.isAllPack = true;
        out.tidUpper = toUpperCopy(ext.substr(p1 + 1));
        out.valid = (out.tidUpper.size() == 16);
        return out;
    }

    size_t p2 = ext.find('|', p1 + 1);
    if (p2 == std::string::npos) return out;

    if (kind == "rawtxt") {
        size_t p3 = ext.find('|', p2 + 1);
        if (p3 == std::string::npos) return out;
        out.isRawTxt = true;
        out.tidUpper = toUpperCopy(ext.substr(p1 + 1, p2 - p1 - 1));
        out.buildId = toUpperCopy(ext.substr(p2 + 1, p3 - p2 - 1));
        out.rawUrl = ext.substr(p3 + 1);
        out.valid = !out.tidUpper.empty() && !out.buildId.empty() && !out.rawUrl.empty();
        return out;
    }

    out.sourceDir = kind;
    out.tidUpper = toUpperCopy(ext.substr(p1 + 1, p2 - p1 - 1));
    out.buildId = toUpperCopy(ext.substr(p2 + 1));
    out.valid = isValidSourceDir(out.sourceDir) &&
                !out.tidUpper.empty() && !out.buildId.empty();
    return out;
}

/** @brief Parse all cheat blocks from a switch-cheats-db Build ID JSON object */
void appendBlocksFromBuildObject(yyjson_val* buildObj, std::vector<cheatSanitizer::CheatBlock>& outBlocks, size_t& droppedInvalid) {
    if (!buildObj || !yyjson_is_obj(buildObj)) return;

    yyjson_val* key = nullptr;
    yyjson_val* val = nullptr;
    size_t idx = 0, max = 0;
    yyjson_obj_foreach(buildObj, idx, max, key, val) {
        const char* title = yyjson_get_str(key);
        const char* body = yyjson_get_str(val);
        if (!title || !*title || !body || !*body) continue;

        std::string raw(body);
        // Handle rare DB entries where the cheat body omits the [Title] / {Master} header line
        size_t firstNonWs = 0;
        if (raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF) {
            firstNonWs = 3;
        }
        while (firstNonWs < raw.size() &&
               (raw[firstNonWs] == ' ' || raw[firstNonWs] == '\t' || raw[firstNonWs] == '\r' || raw[firstNonWs] == '\n')) {
            ++firstNonWs;
        }
        if (firstNonWs < raw.size() && raw[firstNonWs] != '[' && raw[firstNonWs] != '{') {
            std::string t(title);
            if (!t.empty() && (t.front() == '[' || t.front() == '{')) {
                raw = t + "\n" + raw;
            } else {
                raw = "[" + t + "]\n" + raw;
            }
        }

        size_t dropped = 0;
        auto parsed = cheatSanitizer::parseBlocks(raw, &dropped);
        droppedInvalid += dropped;
        for (auto& b : parsed) {
            outBlocks.push_back(std::move(b));
        }
    }
}

/** @brief Serialize merged CheatBlocks into 100% Atmosphere dmnt:cht valid .txt */
struct SerializedBuildCheats {
    std::string txtContent;
    std::vector<std::string> cheatTitles;
    std::string fingerprint;
    size_t droppedInvalid = 0;
    size_t droppedLimit = 0;
};

SerializedBuildCheats serializeMergedBlocks(const std::vector<cheatSanitizer::CheatBlock>& blocks, size_t preDropped = 0) {
    SerializedBuildCheats out;
    auto sanitized = cheatSanitizer::serializeBlocks(blocks);
    out.txtContent = std::move(sanitized.txtContent);
    out.cheatTitles = std::move(sanitized.titles);
    out.droppedInvalid = preDropped + sanitized.droppedInvalid;
    out.droppedLimit = sanitized.droppedLimit;
    out.fingerprint = hexHash8(out.txtContent);
    return out;
}

std::string extractAttribution(yyjson_val* root) {
    if (!root || !yyjson_is_obj(root)) return "";
    yyjson_val* attr = yyjson_obj_get(root, "attribution");
    if (!attr || !yyjson_is_obj(attr)) return "";

    std::string out;
    yyjson_val* key = nullptr;
    yyjson_val* val = nullptr;
    size_t idx = 0, max = 0;
    yyjson_obj_foreach(attr, idx, max, key, val) {
        const char* v = yyjson_get_str(val);
        if (v && *v) {
            if (!out.empty()) out += "\n";
            out += v;
        }
    }
    if (out.size() > 1200) out = out.substr(0, 1200) + "...";
    return out;
}

std::string formatSwitchUpdateVersion(const std::string& rawVerKey, bool isLatest) {
    int64_t v = std::strtoll(rawVerKey.c_str(), nullptr, 10);
    std::string label;
    if (v <= 0) {
        label = "Base (v0)";
    } else if (v % 65536 == 0) {
        label = "Update #" + std::to_string(v / 65536);
    } else {
        label = "v" + rawVerKey;
    }
    if (isLatest) label += " (Latest)";
    return label;
}

} // namespace

std::string GitHubCheatsProvider::displayName() const {
    return brls::getStr("page/storeGameList/sourceGitHubCheats");
}

std::string GitHubCheatsProvider::getRepo() const {
    std::string repo = Settings::getString("modShop", "cheatsRepo", config::cheatsDbRepo);
    return repo.empty() ? std::string(config::cheatsDbRepo) : repo;
}

std::string GitHubCheatsProvider::getBranch() const {
    std::string branch = Settings::getString("modShop", "cheatsBranch", config::cheatsDbBranch);
    return branch.empty() ? std::string(config::cheatsDbBranch) : branch;
}

std::vector<GitHubCheatsProvider::CheatRepoSource> GitHubCheatsProvider::getRepoSources() const {
    std::string primaryRepo = getRepo();
    std::string primaryBranch = getBranch();
    std::vector<CheatRepoSource> sources;
    sources.push_back({primaryRepo, primaryBranch, false});
    // When using the default CostelaCNX DB, automatically merge sthetix/nx-cheats-db
    // (151k+ cheats / 3,105+ titles including CheatSlips & latest game update Build IDs).
    if (primaryRepo == config::cheatsDbRepo &&
        std::string(config::cheatsDbMirrorRepo) != primaryRepo) {
        sources.push_back({config::cheatsDbMirrorRepo, config::cheatsDbMirrorBranch, true});
    }
    return sources;
}

void GitHubCheatsProvider::refreshCatalog() {
    std::lock_guard<std::mutex> lock(m_cacheMutex);
    m_jsonCache.clear();
    appLog::info("GitHubCheats", "Cleared cheat JSON cache for refresh");
}

bool GitHubCheatsProvider::fetchRawJsonFromRepoCached(
    const std::string& repo,
    const std::string& branch,
    const std::string& relPath,
    std::string& outBody,
    long& outHttpStatus,
    std::stop_token token) {

    outBody.clear();
    outHttpStatus = 0;

    auto now = std::chrono::steady_clock::now();
    std::string cacheKey = repo + ":" + branch + ":" + relPath;
    {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        for (auto it = m_jsonCache.begin(); it != m_jsonCache.end(); ) {
            if (it->key == cacheKey) {
                if ((now - it->fetchedAt) < CHEAT_CACHE_TTL) {
                    if (it->notFound) {
                        outHttpStatus = 404;
                        return false;
                    }
                    outBody = it->body;
                    outHttpStatus = 200;
                    return true;
                }
                it = m_jsonCache.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::string url = "https://raw.githubusercontent.com/" + repo + "/" + branch + "/" + relPath;
    std::string buffer;
    bool overflow = false;
    http::Response resp;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (token.stop_requested()) return false;
        buffer.clear();
        overflow = false;

        http::Request req;
        req.method = http::Method::Get;
        req.url = url;
        req.token = token;
        req.freshConnect = (attempt > 0);
        req.headers = {{"Accept", "application/json"}};

        resp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
            if (buffer.size() + size > MAX_CHEAT_JSON_BYTES) {
                overflow = true;
                return false;
            }
            buffer.append(reinterpret_cast<const char*>(data), size);
            return true;
        });

        outHttpStatus = resp.statusCode;
        if (overflow || resp.cancelled || api::utils::isOk(resp) || resp.statusCode == 404) {
            break;
        }
        // Only retry transient transport/socket failures (statusCode == 0)
        if (resp.statusCode != 0) {
            break;
        }
    }

    auto storeCacheEntry = [&](CachedJsonEntry entry) {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        for (auto it = m_jsonCache.begin(); it != m_jsonCache.end(); ) {
            if (it->key == entry.key) it = m_jsonCache.erase(it);
            else ++it;
        }
        size_t totalBytes = entry.body.size();
        for (const auto& existing : m_jsonCache) totalBytes += existing.body.size();
        while (!m_jsonCache.empty() &&
               (m_jsonCache.size() >= MAX_CACHE_ENTRIES || totalBytes > MAX_CACHE_TOTAL_BYTES)) {
            totalBytes -= m_jsonCache.front().body.size();
            m_jsonCache.erase(m_jsonCache.begin());
        }
        m_jsonCache.push_back(std::move(entry));
    };

    if (outHttpStatus == 404 && !resp.cancelled) {
        storeCacheEntry({cacheKey, "", true, std::chrono::steady_clock::now()});
        return false;
    }

    if (overflow || resp.cancelled || !api::utils::isOk(resp) || buffer.empty()) {
        return false;
    }

    storeCacheEntry({cacheKey, buffer, false, std::chrono::steady_clock::now()});
    outBody = std::move(buffer);
    return true;
}

bool GitHubCheatsProvider::fetchRawJsonCached(
    const std::string& relPath,
    std::string& outBody,
    long& outHttpStatus,
    std::stop_token token) {
    return fetchRawJsonFromRepoCached(getRepo(), getBranch(), relPath, outBody, outHttpStatus, token);
}

void GitHubCheatsProvider::collectSourceDirCheats(
    const std::string& sourceDir,
    const std::string& tidUpper,
    bool skipRedundantMirrorSubdirs,
    std::map<std::string, std::vector<cheatSanitizer::CheatBlock>>& outByBid,
    std::unordered_map<std::string, size_t>& outDroppedByBid,
    std::string& outAttribution,
    bool& outAnyNetworkSuccess,
    bool& outAnyNotFound,
    std::stop_token token) {

    for (const auto& src : getRepoSources()) {
        if (token.stop_requested()) return;
        // sthetix/nx-cheats-db's cheats/<TID>.json already includes 100% of its cheats_gbatemp & cheats_gfx
        if (src.isMirror && skipRedundantMirrorSubdirs && sourceDir != "cheats") continue;

        std::string jsonBody;
        long status = 0;
        if (!fetchRawJsonFromRepoCached(src.repo, src.branch, sourceDir + "/" + tidUpper + ".json", jsonBody, status, token)) {
            if (status == 404) outAnyNotFound = true;
            continue;
        }
        outAnyNetworkSuccess = true;

        yyjson_doc* doc = yyjson_read(jsonBody.data(), jsonBody.size(), 0);
        if (!doc) continue;

        yyjson_val* root = yyjson_doc_get_root(doc);
        if (root && yyjson_is_obj(root)) {
            if (outAttribution.empty()) {
                outAttribution = extractAttribution(root);
            }
            yyjson_val* key = nullptr;
            yyjson_val* val = nullptr;
            size_t idx = 0, max = 0;
            yyjson_obj_foreach(root, idx, max, key, val) {
                const char* bidStr = yyjson_get_str(key);
                if (!bidStr || !yyjson_is_obj(val)) continue;
                std::string bidUpper = normalizeBuildIdKey(bidStr, tidUpper);
                if (bidUpper.empty()) continue;

                size_t dropped = 0;
                appendBlocksFromBuildObject(val, outByBid[bidUpper], dropped);
                outDroppedByBid[bidUpper] += dropped;
            }
        }
        yyjson_doc_free(doc);
    }
}

GitHubCheatsProvider::BuildVersionInfo GitHubCheatsProvider::fetchBuildVersionInfo(
    const std::string& tidUpper,
    std::stop_token token) {

    BuildVersionInfo info;
    std::unordered_map<std::string, int64_t> bidBestNum;

    for (const auto& src : getRepoSources()) {
        if (token.stop_requested()) return info;
        std::string jsonBody;
        long status = 0;
        if (!fetchRawJsonFromRepoCached(src.repo, src.branch, "versions/" + tidUpper + ".json", jsonBody, status, token)) {
            continue;
        }

        yyjson_doc* doc = yyjson_read(jsonBody.data(), jsonBody.size(), 0);
        if (!doc) continue;

        yyjson_val* root = yyjson_doc_get_root(doc);
        if (root && yyjson_is_obj(root)) {
            yyjson_val* latestVal = yyjson_obj_get(root, "latest");
            int64_t fileLatest = -1;
            if (latestVal && yyjson_is_int(latestVal)) fileLatest = yyjson_get_sint(latestVal);
            else if (latestVal && yyjson_is_uint(latestVal)) fileLatest = static_cast<int64_t>(yyjson_get_uint(latestVal));
            if (fileLatest > info.latestVersion) info.latestVersion = fileLatest;

            yyjson_val* key = nullptr;
            yyjson_val* val = nullptr;
            size_t idx = 0, max = 0;
            yyjson_obj_foreach(root, idx, max, key, val) {
                const char* k = yyjson_get_str(key);
                const char* bid = yyjson_get_str(val);
                if (!k || !bid || !*bid) continue;
                if (std::string(k) == "title" || std::string(k) == "latest") continue;

                std::string bidUpper = normalizeBuildIdKey(bid, tidUpper);
                if (bidUpper.empty()) continue;

                int64_t num = std::strtoll(k, nullptr, 10);
                // Keep first (primary daily DB) mapping if already present; fill gaps from mirror
                if (info.versionToBid.find(num) == info.versionToBid.end()) {
                    info.versionToBid[num] = bidUpper;
                }
                auto bestIt = bidBestNum.find(bidUpper);
                if (bestIt == bidBestNum.end() || num >= bestIt->second) {
                    bidBestNum[bidUpper] = num;
                }
            }
        }

        yyjson_doc_free(doc);
    }

    for (const auto& [bidUpper, num] : bidBestNum) {
        bool isLatest = (info.latestVersion >= 0 && num == info.latestVersion);
        info.bidToLabel[bidUpper] = formatSwitchUpdateVersion(std::to_string(num), isLatest);
    }
    return info;
}

GitHubCheatsProvider::AllVersionsPack GitHubCheatsProvider::buildAllVersionsPack(
    const std::string& tidUpper,
    std::stop_token token) {

    AllVersionsPack pack;
    // Order: primary cheats/ (+ full mirror cheats/) first, then GBAtemp extras, then 60FPS/GFX
    static constexpr const char* kDirs[] = {"cheats", "cheats_gbatemp", "cheats_gfx"};
    std::map<std::string, std::vector<cheatSanitizer::CheatBlock>> mergedByBid;
    std::unordered_map<std::string, size_t> droppedByBid;
    bool anyOk = false;
    bool any404 = false;

    for (const char* sourceDir : kDirs) {
        if (token.stop_requested()) return pack;
        collectSourceDirCheats(sourceDir, tidUpper, true, mergedByBid, droppedByBid, pack.attribution, anyOk, any404, token);
    }

    std::string combinedHashInput;
    for (auto& [bidUpper, blocks] : mergedByBid) {
        auto sanitized = cheatSanitizer::serializeBlocks(blocks);
        sanitized.droppedInvalid += droppedByBid[bidUpper];
        if (sanitized.txtContent.empty() || sanitized.titles.empty()) continue;

        std::string fp = hexHash8(sanitized.txtContent);
        combinedHashInput += bidUpper;
        combinedHashInput.push_back(':');
        combinedHashInput += fp;
        combinedHashInput.push_back(';');

        pack.totalBytes += sanitized.txtContent.size();
        pack.totalCodes += sanitized.titles.size();
        pack.builds.push_back({bidUpper, std::move(sanitized), std::move(fp)});
    }

    if (!combinedHashInput.empty()) {
        pack.combinedFingerprint = hexHash8(combinedHashInput);
    }
    return pack;
}

api::game::GameListResult GitHubCheatsProvider::fetchGameList(
    int page,
    int limit,
    const std::string& keyword,
    StoreGameFilter filter,
    const std::vector<uint64_t>& installedTids,
    std::stop_token token) {

    api::game::GameListResult result;
    if (token.stop_requested()) return result;

    TidMapCache::instance().ensureLoaded(token);

    std::unordered_set<std::string> installedSet;
    for (uint64_t appId : installedTids) {
        installedSet.insert(toUpperCopy(format::appIdHex(appId)));
    }

    std::vector<api::game::GameList> allGames;
    std::unordered_set<std::string> seenTids;
    std::string sourceBadge = (getRepo() == config::cheatsDbRepo) ? "CostelaCNX + sthetix" : "GitHub Cheats";

    // 1. Add locally installed Switch titles first
    if (filter != StoreGameFilter::NotInstalled) {
        for (uint64_t appId : installedTids) {
            if (token.stop_requested()) return result;
            std::string tid = toUpperCopy(format::appIdHex(appId));
            if (tid.empty() || !seenTids.insert(tid).second) continue;

            auto meta = gameNacp::getGameNACP(appId);
            std::string nameEn = gameNacp::getEnglishName(appId);
            auto mapped = TidMapCache::instance().findByTid(tid);

            api::game::GameList item;
            item.gameTid = tid;
            item.gameName = !meta.name.empty() ? meta.name : (!nameEn.empty() ? nameEn : (mapped ? mapped->name : tid));
            item.modCount = 0;
            item.lastUpdate = sourceBadge;
            item.installed = true;
            // Keep isPending = true so StoreGameList's icon loader loads NACP icons and renders cards normally
            allGames.push_back(std::move(item));
        }
    }

    // 2. Append curated titles from tid_map.json
    if (filter != StoreGameFilter::Installed) {
        for (const auto& entry : TidMapCache::instance().allEntries()) {
            if (token.stop_requested()) return result;
            std::string tid = toUpperCopy(entry.tid);
            if (tid.empty() || !seenTids.insert(tid).second) continue;
            bool isInstalled = installedSet.count(tid) > 0;
            if (filter == StoreGameFilter::NotInstalled && isInstalled) continue;

            api::game::GameList item;
            item.gameTid = tid;
            item.gameName = entry.name;
            item.modCount = 0;
            item.lastUpdate = sourceBadge;
            item.installed = isInstalled;
            allGames.push_back(std::move(item));
        }
    }

    // 3. Accent-insensitive keyword filter
    if (!keyword.empty()) {
        std::string kw = foldForSearch(keyword);
        std::vector<api::game::GameList> filtered;
        for (auto& g : allGames) {
            if (foldForSearch(g.gameName).find(kw) != std::string::npos ||
                toLowerCopy(g.gameTid).find(kw) != std::string::npos) {
                filtered.push_back(std::move(g));
            }
        }
        allGames = std::move(filtered);
    }

    // 4. Paginate
    result.total = static_cast<int>(allGames.size());
    int safePage = std::max(1, page);
    int safeLimit = std::max(1, limit);
    size_t start = static_cast<size_t>((safePage - 1) * safeLimit);
    if (start < allGames.size()) {
        size_t end = std::min(allGames.size(), start + static_cast<size_t>(safeLimit));
        result.list.assign(
            std::make_move_iterator(allGames.begin() + static_cast<ptrdiff_t>(start)),
            std::make_move_iterator(allGames.begin() + static_cast<ptrdiff_t>(end)));
    }

    result.success = true;
    return result;
}

api::game::NameResult GitHubCheatsProvider::fetchGameName(const std::string& tid, std::stop_token token) {
    api::game::NameResult result;
    std::string tidUpper = toUpperCopy(tid);

    uint64_t appId = format::appIdFromHex(tidUpper);
    if (appId != 0) {
        auto meta = gameNacp::getGameNACP(appId);
        if (!meta.name.empty()) {
            result.success = true;
            result.name = std::move(meta.name);
            return result;
        }
        std::string en = gameNacp::getEnglishName(appId);
        if (!en.empty()) {
            result.success = true;
            result.name = std::move(en);
            return result;
        }
    }

    if (auto mapped = TidMapCache::instance().findByTid(tidUpper)) {
        result.success = true;
        result.name = mapped->name;
        return result;
    }

    for (const auto& src : getRepoSources()) {
        std::string jsonBody;
        long status = 0;
        if (!fetchRawJsonFromRepoCached(src.repo, src.branch, "versions/" + tidUpper + ".json", jsonBody, status, token)) {
            continue;
        }
        yyjson_doc* doc = yyjson_read(jsonBody.data(), jsonBody.size(), 0);
        if (doc) {
            yyjson_val* root = yyjson_doc_get_root(doc);
            yyjson_val* titleVal = root ? yyjson_obj_get(root, "title") : nullptr;
            const char* title = titleVal ? yyjson_get_str(titleVal) : nullptr;
            if (title && *title) {
                result.success = true;
                result.name = title;
            }
            yyjson_doc_free(doc);
            if (result.success) break;
        }
    }
    return result;
}

api::game::IconResult GitHubCheatsProvider::fetchGameIcon(
    const std::string&,
    const api::game::IconCacheValidator&,
    std::stop_token) {
    // StoreGameList automatically falls back to local NACP icon or default icon
    return {};
}

StoreCategoryListResult GitHubCheatsProvider::fetchCategories(
    const std::string&,
    const std::string&,
    std::stop_token) {

    StoreCategoryListResult result;
    result.success = true;
    result.categories = {
        {"cheats", "Gameplay Cheats"},
        {"cheats_gfx", "60FPS / Graphics"},
        {"cheats_gbatemp", "GBAtemp Cheats"},
    };
    return result;
}

api::mod::ModListResult GitHubCheatsProvider::fetchModList(
    const StoreModQuery& query,
    std::stop_token token) {

    api::mod::ModListResult result;
    result.gameTid = toUpperCopy(query.gameTid);
    result.gameName = query.gameNameHint;
    if (token.stop_requested()) return result;

    auto versionInfo = fetchBuildVersionInfo(result.gameTid, token);
    if (token.stop_requested()) return result;

    // Detect the console's installed update version and exact Build ID (dmnt:cht live > versions.json)
    uint64_t appId = format::appIdFromHex(result.gameTid);
    int64_t installedUpdateVer = gameNacp::getInstalledUpdateVersion(appId);
    std::string installedBid = gameNacp::getRunningBuildId(appId);
    if (installedBid.empty() && installedUpdateVer >= 0) {
        auto vIt = versionInfo.versionToBid.find(installedUpdateVer);
        if (vIt != versionInfo.versionToBid.end()) {
            installedBid = vIt->second;
        }
    }

    std::vector<std::pair<std::string, std::string>> sources;
    if (query.categoryId.empty() || query.categoryId == "cheats") {
        sources.emplace_back("cheats", sourceDirCategory("cheats"));
    }
    if (query.categoryId.empty() || query.categoryId == "cheats_gfx") {
        sources.emplace_back("cheats_gfx", sourceDirCategory("cheats_gfx"));
    }
    if (query.categoryId.empty() || query.categoryId == "cheats_gbatemp") {
        sources.emplace_back("cheats_gbatemp", sourceDirCategory("cheats_gbatemp"));
    }

    std::vector<api::mod::ModList> allEntries;
    std::vector<api::mod::ModList> installedEntries;
    std::unordered_set<std::string> seenPrimarySignatures;
    bool anyNetworkSuccess = false;
    bool anyNotFound = false;
    std::string kwLower = toLowerCopy(query.keyword);
    bool browsingAll = query.categoryId.empty();
    std::string authorLabel = (getRepo() == config::cheatsDbRepo) ? "CostelaCNX + sthetix" : getRepo();

    for (const auto& [sourceDir, catLabel] : sources) {
        if (token.stop_requested()) return result;

        std::map<std::string, std::vector<cheatSanitizer::CheatBlock>> mergedByBid;
        std::unordered_map<std::string, size_t> droppedByBid;
        std::string unusedAttr;
        collectSourceDirCheats(
            sourceDir,
            result.gameTid,
            browsingAll,
            mergedByBid,
            droppedByBid,
            unusedAttr,
            anyNetworkSuccess,
            anyNotFound,
            token);

        for (const auto& [bidUpper, blocks] : mergedByBid) {
            auto serialized = serializeMergedBlocks(blocks, droppedByBid[bidUpper]);
            if (serialized.cheatTitles.empty()) continue;

            std::string sig = bidUpper + ":" + serialized.fingerprint;
            if (sourceDir == "cheats") {
                seenPrimarySignatures.insert(sig);
            } else if (sourceDir == "cheats_gbatemp" && browsingAll &&
                       seenPrimarySignatures.count(sig) > 0) {
                // Avoid redundant identical entries when browsing "All"; still shown in GBAtemp filter
                continue;
            }

            auto verIt = versionInfo.bidToLabel.find(bidUpper);
            std::string verHint = (verIt != versionInfo.bidToLabel.end()) ? verIt->second : bidUpper.substr(0, 8);
            bool matchesInstalled = !installedBid.empty() && (bidUpper == installedBid);
            if (matchesInstalled) {
                verHint = "★ " + verHint + " (Installed)";
            }

            std::string extId = sourceDir + "|" + result.gameTid + "|" + bidUpper;
            std::string modName = std::string(sourceDirPrefix(sourceDir)) + bidUpper +
                                  " (" + std::to_string(serialized.cheatTitles.size()) + ")";

            if (!kwLower.empty()) {
                bool match = (toLowerCopy(bidUpper).find(kwLower) != std::string::npos) ||
                             (toLowerCopy(verHint).find(kwLower) != std::string::npos) ||
                             (toLowerCopy(modName).find(kwLower) != std::string::npos);
                if (!match) {
                    for (const auto& t : serialized.cheatTitles) {
                        if (toLowerCopy(t).find(kwLower) != std::string::npos) {
                            match = true;
                            break;
                        }
                    }
                }
                if (!match) continue;
            }

            api::mod::ModList item;
            item.modId = stableCheatModId(extId);
            item.externalId = std::move(extId);
            item.providerKey = providerKey();
            item.modName = std::move(modName);
            item.modType = (sourceDir == "cheats_gfx") ? "performance" : "cheat";
            item.categoryName = catLabel;
            item.modVersion = std::to_string(serialized.cheatTitles.size()) + " codes";
            item.gameVersion = verHint;
            item.author = authorLabel;
            item.authorLink = "https://github.com/" + getRepo();
            item.fileCrc32 = serialized.fingerprint;
            // Keep default isPending = true so StoreModList::showCard() unlocks RecyclingGrid interaction
            if (matchesInstalled) {
                installedEntries.push_back(std::move(item));
            } else {
                allEntries.push_back(std::move(item));
            }
        }
    }

    // Place Build IDs matching the console's installed game update first
    if (!installedEntries.empty()) {
        installedEntries.insert(installedEntries.end(),
            std::make_move_iterator(allEntries.begin()),
            std::make_move_iterator(allEntries.end()));
        allEntries = std::move(installedEntries);
    }

    // Prepend "[All Versions]" complete cheat pack when browsing All with no keyword filter
    if (browsingAll && kwLower.empty() && anyNetworkSuccess && !allEntries.empty()) {
        auto allPack = buildAllVersionsPack(result.gameTid, token);
        if (!allPack.builds.empty()) {
            bool hasInstalledMatch = false;
            if (!installedBid.empty()) {
                for (const auto& b : allPack.builds) {
                    if (b.buildId == installedBid) {
                        hasInstalledMatch = true;
                        break;
                    }
                }
            }

            std::string packVerLabel = "All Versions";
            if (hasInstalledMatch) {
                packVerLabel = "★ Match · " + installedBid.substr(0, 8);
            } else if (!installedBid.empty()) {
                packVerLabel = "[!] Missing " + installedBid.substr(0, 8);
            } else if (installedUpdateVer > 0) {
                packVerLabel = "[!] Upd #" + std::to_string(installedUpdateVer / 65536) + " N/A";
            }

            std::string extId = "all|" + result.gameTid;
            api::mod::ModList packItem;
            packItem.modId = stableCheatModId(extId);
            packItem.externalId = std::move(extId);
            packItem.providerKey = providerKey();
            packItem.modName = "[All Versions] Complete Cheats (" + std::to_string(allPack.builds.size()) + " Build IDs)";
            packItem.modType = "cheat";
            packItem.categoryName = "All Versions";
            packItem.modVersion = std::to_string(allPack.totalCodes) + " codes";
            packItem.gameVersion = std::move(packVerLabel);
            packItem.author = authorLabel;
            packItem.authorLink = "https://github.com/" + getRepo();
            packItem.fileCrc32 = allPack.combinedFingerprint;
            allEntries.insert(allEntries.begin(), std::move(packItem));
        }
    }

    // Fallback for custom third-party GitHub repos organized as cheats/<TID>/<BUILD_ID>.txt
    if (allEntries.empty() && !anyNetworkSuccess && anyNotFound &&
        getRepo() != config::cheatsDbRepo &&
        (query.categoryId.empty() || query.categoryId == "cheats")) {
        std::string apiUrl = "https://api.github.com/repos/" + getRepo() + "/contents/cheats/" + result.gameTid + "?ref=" + getBranch();
        http::Request req;
        req.method = http::Method::Get;
        req.url = apiUrl;
        req.token = token;
        req.headers = {{"Accept", "application/vnd.github+json"}};

        auto resp = http::requestToMemory(req);
        if (api::utils::isOk(resp)) {
            anyNetworkSuccess = true;
            yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
            if (doc) {
                yyjson_val* root = yyjson_doc_get_root(doc);
                if (root && yyjson_is_arr(root)) {
                    size_t idx = 0, max = 0;
                    yyjson_val* elem = nullptr;
                    yyjson_arr_foreach(root, idx, max, elem) {
                        if (!yyjson_is_obj(elem)) continue;
                        yyjson_val* nameV = yyjson_obj_get(elem, "name");
                        yyjson_val* dlV = yyjson_obj_get(elem, "download_url");
                        yyjson_val* shaV = yyjson_obj_get(elem, "sha");
                        const char* name = nameV ? yyjson_get_str(nameV) : nullptr;
                        const char* dlUrl = dlV ? yyjson_get_str(dlV) : nullptr;
                        const char* sha = shaV ? yyjson_get_str(shaV) : nullptr;
                        if (!name || !dlUrl) continue;

                        std::string fileName(name);
                        if (fileName.size() < 5 || toLowerCopy(fileName.substr(fileName.size() - 4)) != ".txt") continue;
                        std::string bidUpper = toUpperCopy(fileName.substr(0, fileName.size() - 4));

                        if (!kwLower.empty() && toLowerCopy(fileName).find(kwLower) == std::string::npos) continue;

                        std::string extId = "rawtxt|" + result.gameTid + "|" + bidUpper + "|" + std::string(dlUrl);
                        api::mod::ModList item;
                        item.modId = stableCheatModId(extId);
                        item.externalId = std::move(extId);
                        item.providerKey = providerKey();
                        item.modName = "[Cheats] " + bidUpper;
                        item.modType = "cheat";
                        item.categoryName = "Gameplay Cheats";
                        item.gameVersion = bidUpper.substr(0, std::min<size_t>(8, bidUpper.size()));
                        item.author = getRepo();
                        item.authorLink = "https://github.com/" + getRepo();
                        item.fileCrc32 = sha ? std::string(sha).substr(0, std::min<size_t>(12, std::strlen(sha))) : "";
                        allEntries.push_back(std::move(item));
                    }
                }
                yyjson_doc_free(doc);
            }
        }
    }

    if (!anyNetworkSuccess && !anyNotFound) {
        result.error = brls::getStr("other/api/networkError");
        return result;
    }

    result.total = static_cast<int>(allEntries.size());
    int safePage = std::max(1, query.page);
    int safeLimit = std::max(1, query.limit);
    size_t start = static_cast<size_t>((safePage - 1) * safeLimit);
    if (start < allEntries.size()) {
        size_t end = std::min(allEntries.size(), start + static_cast<size_t>(safeLimit));
        result.list.assign(
            std::make_move_iterator(allEntries.begin() + static_cast<ptrdiff_t>(start)),
            std::make_move_iterator(allEntries.begin() + static_cast<ptrdiff_t>(end)));
    }

    result.success = true;
    return result;
}

api::mod::ModDetailResult GitHubCheatsProvider::fetchModDetail(
    const StoreModDetailRequest& request,
    std::stop_token token) {

    api::mod::ModDetailResult result;
    auto parsed = parseExternalId(request.externalId);
    if (!parsed.valid) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    auto& d = result.detail;
    d.modId = request.modId > 0 ? request.modId : stableCheatModId(request.externalId);
    d.externalId = request.externalId;
    d.providerKey = providerKey();
    d.gameTid = parsed.tidUpper;
    d.gameName = request.gameNameHint;
    d.gameNameEn = request.gameNameHint;
    std::string sourceDisplay = (getRepo() == config::cheatsDbRepo)
        ? (std::string(config::cheatsDbRepo) + " + " + config::cheatsDbMirrorRepo)
        : getRepo();
    d.author = (getRepo() == config::cheatsDbRepo) ? "CostelaCNX + sthetix" : getRepo();
    d.authorLink = "https://github.com/" + getRepo();
    d.profileUrl = d.authorLink;

    if (parsed.isAllPack) {
        auto allPack = buildAllVersionsPack(parsed.tidUpper, token);
        if (allPack.builds.empty()) {
            result.error = brls::getStr("other/api/networkError");
            return result;
        }
        auto versionInfo = fetchBuildVersionInfo(parsed.tidUpper, token);
        uint64_t appId = format::appIdFromHex(parsed.tidUpper);
        int64_t installedUpdateVer = gameNacp::getInstalledUpdateVersion(appId);
        std::string installedBid = gameNacp::getRunningBuildId(appId);
        if (installedBid.empty() && installedUpdateVer >= 0) {
            auto vIt = versionInfo.versionToBid.find(installedUpdateVer);
            if (vIt != versionInfo.versionToBid.end()) installedBid = vIt->second;
        }

        bool hasInstalledMatch = false;
        if (!installedBid.empty()) {
            for (const auto& b : allPack.builds) {
                if (b.buildId == installedBid) {
                    hasInstalledMatch = true;
                    break;
                }
            }
        }

        d.modName = "[All Versions] Cheats " + parsed.tidUpper;
        d.modType = "cheat";
        d.categoryName = "All Versions";
        d.modVersion = std::to_string(allPack.totalCodes) + " codes";
        d.gameVersion = hasInstalledMatch
            ? ("★ Match · " + installedBid.substr(0, 8))
            : ("All Versions (" + std::to_string(allPack.builds.size()) + " BIDs)");
        d.fileSize = static_cast<int64_t>(allPack.totalBytes);
        d.fileCrc32 = allPack.combinedFingerprint;
        d.profileUrl = "https://github.com/" + getRepo();

        std::string desc = "Title ID: " + parsed.tidUpper +
                           "\nMode: All Versions Complete Pack (cheats + GBAtemp + 60FPS/GFX + CheatSlips merged)" +
                           "\nSource: " + sourceDisplay +
                           "\nInstall Path: /atmosphere/contents/" + parsed.tidUpper + "/cheats/<BUILD_ID>.txt";
        if (installedUpdateVer >= 0 || !installedBid.empty()) {
            desc += "\nConsole Installed: ";
            if (installedUpdateVer >= 0) desc += formatSwitchUpdateVersion(std::to_string(installedUpdateVer), false);
            if (!installedBid.empty()) desc += (installedUpdateVer >= 0 ? " " : "") + std::string("(Build ID: ") + installedBid + ")";
            if (hasInstalledMatch) {
                desc += "\n[OK] Matching cheats for your installed Switch version are INCLUDED!";
            } else if (!installedBid.empty()) {
                desc += "\n[!] WARNING: No cheats exist yet for your installed Build ID (" + installedBid +
                        "). EdiZon ONLY displays cheats matching the exact running Build ID!";
            } else if (installedUpdateVer > 0) {
                desc += "\n[!] WARNING: Your installed update (" + formatSwitchUpdateVersion(std::to_string(installedUpdateVer), false) +
                        ") is newer than the Build IDs available in the cheat databases. EdiZon requires an exact Build ID match!";
            }
        }
        desc += "\n\nIncluded Build IDs (" + std::to_string(allPack.builds.size()) + "):\n";

        size_t totalTrimmed = 0;
        for (const auto& b : allPack.builds) {
            auto vIt = versionInfo.bidToLabel.find(b.buildId);
            std::string verHint = (vIt != versionInfo.bidToLabel.end()) ? vIt->second : "Unknown update";
            bool isMatch = !installedBid.empty() && (b.buildId == installedBid);
            desc += "• " + b.buildId + ".txt — " + verHint +
                    " (" + std::to_string(b.sanitized.titles.size()) + " codes)";
            if (isMatch) desc += " [★ Installed]";
            desc += "\n";
            totalTrimmed += (b.sanitized.droppedLimit + b.sanitized.droppedInvalid);
        }
        if (totalTrimmed > 0) {
            desc += "\nAtmosphere dmnt:cht Sanitizer: filtered " + std::to_string(totalTrimmed) +
                    " invalid/overflow entries (enforcing <=127 cheats, <=256 opcodes, <64KB per file).\n";
        }
        if (!allPack.attribution.empty()) {
            desc += "\nCredits / Notes:\n" + allPack.attribution;
        }
        d.description = std::move(desc);

        api::mod::StoreFileInfo file;
        file.fileId = request.externalId;
        file.fileName = parsed.tidUpper + " (" + std::to_string(allPack.builds.size()) + " Build IDs)";
        file.downloadUrl = d.profileUrl;
        file.fileSize = d.fileSize;
        file.checksum = d.fileCrc32;
        file.description = hasInstalledMatch
            ? ("★ Matches installed BID · " + std::to_string(allPack.totalCodes) + " codes")
            : ("All Versions · " + std::to_string(allPack.totalCodes) + " codes (Atmosphere validated)");
        file.isCheatPack = true;
        file.buildId = "ALL";
        file.structureChecked = true;
        file.compatibility = api::mod::StoreFileCompat::Compatible;
        file.hasCheats = true;
        file.compatibilitySummary = "[cheats] All " + std::to_string(allPack.builds.size()) + " Build IDs";
        d.files.push_back(std::move(file));

        result.success = true;
        return result;
    }

    if (parsed.isRawTxt) {
        d.modName = "[Cheats] " + parsed.buildId;
        d.modType = "cheat";
        d.categoryName = "Gameplay Cheats";
        d.gameVersion = parsed.buildId.substr(0, std::min<size_t>(8, parsed.buildId.size()));

        // Fetch preview of raw cheat file (capped at 512 KB)
        http::Request req;
        req.method = http::Method::Get;
        req.url = parsed.rawUrl;
        req.token = token;
        std::string preview;
        auto resp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
            if (preview.size() + size > 512 * 1024) return false;
            preview.append(reinterpret_cast<const char*>(data), size);
            return true;
        });

        std::string desc = "Title ID: " + parsed.tidUpper + "\nBuild ID: " + parsed.buildId +
                           "\nTarget: /atmosphere/contents/" + parsed.tidUpper + "/cheats/" + parsed.buildId + ".txt\n";
        if (api::utils::isOk(resp) && !preview.empty()) {
            auto sanitized = cheatSanitizer::sanitizeText(preview);
            d.fileSize = static_cast<int64_t>(sanitized.txtContent.size());
            d.fileCrc32 = hexHash8(sanitized.txtContent);
            desc += "\nIncluded codes (" + std::to_string(sanitized.titles.size()) + "):\n";
            size_t shown = std::min(sanitized.titles.size(), MAX_PREVIEW_CHEAT_TITLES);
            for (size_t i = 0; i < shown; ++i) {
                desc += "• " + sanitized.titles[i] + "\n";
            }
        }
        d.description = std::move(desc);

        api::mod::StoreFileInfo file;
        file.fileId = request.externalId;
        file.fileName = parsed.buildId + ".txt";
        file.downloadUrl = parsed.rawUrl;
        file.fileSize = d.fileSize;
        file.checksum = d.fileCrc32;
        file.isRawCheatTxt = true;
        file.buildId = parsed.buildId;
        file.structureChecked = true;
        file.compatibility = api::mod::StoreFileCompat::Compatible;
        file.hasCheats = true;
        file.compatibilitySummary = "[cheats] Build ID: " + parsed.buildId;
        d.files.push_back(std::move(file));

        result.success = true;
        return result;
    }

    // Standard switch-cheats-db JSON mode (merged across primary + mirror repos)
    std::map<std::string, std::vector<cheatSanitizer::CheatBlock>> mergedByBid;
    std::unordered_map<std::string, size_t> droppedByBid;
    std::string attribution;
    bool anyOk = false;
    bool any404 = false;
    collectSourceDirCheats(parsed.sourceDir, parsed.tidUpper, false, mergedByBid, droppedByBid, attribution, anyOk, any404, token);

    auto bidIt = mergedByBid.find(parsed.buildId);
    if (bidIt == mergedByBid.end() || bidIt->second.empty()) {
        result.error = anyOk ? api::utils::getParseErrorMessage() : brls::getStr("other/api/networkError");
        return result;
    }

    auto versionInfo = fetchBuildVersionInfo(parsed.tidUpper, token);
    uint64_t appId = format::appIdFromHex(parsed.tidUpper);
    int64_t installedUpdateVer = gameNacp::getInstalledUpdateVersion(appId);
    std::string installedBid = gameNacp::getRunningBuildId(appId);
    if (installedBid.empty() && installedUpdateVer >= 0) {
        auto vIt = versionInfo.versionToBid.find(installedUpdateVer);
        if (vIt != versionInfo.versionToBid.end()) installedBid = vIt->second;
    }

    auto serialized = serializeMergedBlocks(bidIt->second, droppedByBid[parsed.buildId]);
    if (serialized.txtContent.empty()) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    auto verIt = versionInfo.bidToLabel.find(parsed.buildId);
    std::string verHint = (verIt != versionInfo.bidToLabel.end()) ? verIt->second : parsed.buildId.substr(0, 8);
    bool isGfx = (parsed.sourceDir == "cheats_gfx");

    d.modName = std::string(sourceDirPrefix(parsed.sourceDir)) + parsed.buildId;
    d.modType = isGfx ? "performance" : "cheat";
    d.categoryName = sourceDirCategory(parsed.sourceDir);
    d.modVersion = std::to_string(serialized.cheatTitles.size()) + " codes";
    d.gameVersion = (!installedBid.empty() && installedBid == parsed.buildId) ? ("★ " + verHint + " (Installed)") : verHint;
    d.fileSize = static_cast<int64_t>(serialized.txtContent.size());
    d.fileCrc32 = serialized.fingerprint;
    d.profileUrl = "https://github.com/" + getRepo() + "/blob/" + getBranch() + "/" + parsed.sourceDir + "/" + parsed.tidUpper + ".json";

    std::string desc = "Title ID: " + parsed.tidUpper +
                       "\nBuild ID: " + parsed.buildId +
                       "\nGame Version: " + verHint +
                       "\nSource: " + sourceDisplay + " (" + parsed.sourceDir + ")" +
                       "\nInstall Path: /atmosphere/contents/" + parsed.tidUpper + "/cheats/" + parsed.buildId + ".txt";
    if (installedUpdateVer >= 0 || !installedBid.empty()) {
        desc += "\nConsole Installed: ";
        if (installedUpdateVer >= 0) desc += formatSwitchUpdateVersion(std::to_string(installedUpdateVer), false);
        if (!installedBid.empty()) {
            desc += (installedUpdateVer >= 0 ? " " : "") + std::string("(Build ID: ") + installedBid + ")";
            if (installedBid != parsed.buildId) {
                desc += "\n[!] Warning: Your Switch game Build ID (" + installedBid +
                        ") differs from this file (" + parsed.buildId + "). Use '[All Versions]' or select Build ID " + installedBid + "!";
            } else {
                desc += "\n[OK] Matches your Switch's installed Build ID!";
            }
        }
    }
    if (serialized.droppedLimit > 0 || serialized.droppedInvalid > 0) {
        desc += "\nAtmosphere dmnt:cht Sanitizer: kept " + std::to_string(serialized.cheatTitles.size()) +
                " valid codes (filtered " + std::to_string(serialized.droppedInvalid) + " invalid, " +
                std::to_string(serialized.droppedLimit) + " over 127-cheat/64KB limit).";
    }
    desc += "\n\nIncluded Codes (" + std::to_string(serialized.cheatTitles.size()) + "):\n";

    size_t shown = std::min(serialized.cheatTitles.size(), MAX_PREVIEW_CHEAT_TITLES);
    for (size_t i = 0; i < shown; ++i) {
        desc += "• " + serialized.cheatTitles[i] + "\n";
    }
    if (serialized.cheatTitles.size() > shown) {
        desc += "... +" + std::to_string(serialized.cheatTitles.size() - shown) + " more\n";
    }
    if (!attribution.empty()) {
        desc += "\nCredits / Notes:\n" + attribution;
    }
    d.description = std::move(desc);

    api::mod::StoreFileInfo file;
    file.fileId = request.externalId;
    file.fileName = parsed.buildId + ".txt";
    file.downloadUrl = "https://raw.githubusercontent.com/" + getRepo() + "/" + getBranch() + "/" + parsed.sourceDir + "/" + parsed.tidUpper + ".json";
    file.fileSize = d.fileSize;
    file.checksum = d.fileCrc32;
    file.description = d.categoryName + " · " + verHint;
    file.isRawCheatTxt = true;
    file.buildId = parsed.buildId;
    file.structureChecked = true;
    file.compatibility = api::mod::StoreFileCompat::Compatible;
    file.hasCheats = true;
    file.compatibilitySummary = "[cheats] Build ID: " + parsed.buildId;
    d.files.push_back(std::move(file));

    result.success = true;
    return result;
}

bool GitHubCheatsProvider::inspectFileStructure(api::mod::StoreFileInfo& file, std::stop_token) {
    file.structureChecked = true;
    file.compatibility = api::mod::StoreFileCompat::Compatible;
    file.hasCheats = true;
    if (file.compatibilitySummary.empty()) {
        file.compatibilitySummary = "[cheats] Build ID: " + file.buildId;
    }
    return true;
}

api::mod::ScreenshotResult GitHubCheatsProvider::fetchScreenshot(const std::string&, std::stop_token) {
    return {};
}

api::ApiResult GitHubCheatsProvider::downloadModFile(
    const api::mod::StoreFileInfo& file,
    const std::string& destPath,
    DownloadProgressCallback progress,
    std::stop_token token) {

    api::ApiResult result;
    auto parsed = parseExternalId(file.fileId);
    if (!parsed.valid) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    if (parsed.isAllPack) {
        auto allPack = buildAllVersionsPack(parsed.tidUpper, token);
        if (token.stop_requested()) return result;
        if (allPack.builds.empty()) {
            result.error = brls::getStr("other/api/networkError");
            return result;
        }
        if (!fs::ensureDir(destPath)) {
            result.error = brls::getStr("other/installer/writeFailed", "MKDIR");
            return result;
        }

        size_t writtenBytes = 0;
        for (const auto& b : allPack.builds) {
            if (token.stop_requested()) return result;
            std::string filePath = destPath + "/" + b.buildId + ".txt";
            uint32_t rc = fs::writeFile(filePath, b.sanitized.txtContent.data(), b.sanitized.txtContent.size());
            if (rc != 0) {
                result.error = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                return result;
            }
            writtenBytes += b.sanitized.txtContent.size();
            if (progress) progress(allPack.totalBytes, writtenBytes);
        }

        appLog::info("GitHubCheats", "Staged All-Versions pack for " + parsed.tidUpper +
            ": " + std::to_string(allPack.builds.size()) + " Build IDs (" + std::to_string(writtenBytes) + " bytes)");
        result.success = true;
        return result;
    }

    if (parsed.isRawTxt) {
        auto resp = api::utils::downloadToFile(parsed.rawUrl, destPath, progress, token);
        if (resp.cancelled) return result;
        if (!api::utils::isOk(resp)) {
            result.error = brls::getStr("other/api/networkError");
            return result;
        }
        auto rawBytes = fs::readFile(destPath);
        if (!rawBytes.empty()) {
            std::string rawStr(reinterpret_cast<const char*>(rawBytes.data()), rawBytes.size());
            auto sanitized = cheatSanitizer::sanitizeText(rawStr);
            if (!sanitized.txtContent.empty() && sanitized.modified) {
                fs::writeFile(destPath, sanitized.txtContent.data(), sanitized.txtContent.size());
            }
        }
        result.success = true;
        return result;
    }

    std::map<std::string, std::vector<cheatSanitizer::CheatBlock>> mergedByBid;
    std::unordered_map<std::string, size_t> droppedByBid;
    std::string unusedAttr;
    bool anyOk = false;
    bool any404 = false;
    collectSourceDirCheats(parsed.sourceDir, parsed.tidUpper, false, mergedByBid, droppedByBid, unusedAttr, anyOk, any404, token);
    if (token.stop_requested()) return result;

    auto bidIt = mergedByBid.find(parsed.buildId);
    if (bidIt == mergedByBid.end() || bidIt->second.empty()) {
        result.error = anyOk ? api::utils::getParseErrorMessage() : brls::getStr("other/api/networkError");
        return result;
    }

    auto serialized = serializeMergedBlocks(bidIt->second, droppedByBid[parsed.buildId]);
    if (serialized.txtContent.empty()) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    auto slash = destPath.rfind('/');
    if (slash != std::string::npos && slash > 0) fs::ensureDir(destPath.substr(0, slash));

    uint32_t rc = fs::writeFile(destPath, serialized.txtContent.data(), serialized.txtContent.size());
    if (rc != 0) {
        result.error = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
        return result;
    }

    if (progress) progress(serialized.txtContent.size(), serialized.txtContent.size());
    result.success = true;
    return result;
}

api::mod::ModUpdateCheckResult GitHubCheatsProvider::checkModUpdates(
    const std::string& gameTid,
    const std::string& modsJson,
    std::stop_token token) {

    api::mod::ModUpdateCheckResult result;
    if (modsJson.empty() || token.stop_requested()) {
        result.success = true;
        return result;
    }

    std::unordered_map<int, std::string> installedMap;
    yyjson_doc* inDoc = yyjson_read(modsJson.data(), modsJson.size(), 0);
    if (inDoc) {
        yyjson_val* root = yyjson_doc_get_root(inDoc);
        if (root && yyjson_is_obj(root)) {
            yyjson_val* k = nullptr;
            yyjson_val* v = nullptr;
            size_t idx = 0, max = 0;
            yyjson_obj_foreach(root, idx, max, k, v) {
                const char* ks = yyjson_get_str(k);
                const char* vs = yyjson_get_str(v);
                if (ks && vs && *vs) {
                    int id = std::atoi(ks);
                    if (id > 0) installedMap[id] = vs;
                }
            }
        }
        yyjson_doc_free(inDoc);
    }

    if (installedMap.empty()) {
        result.success = true;
        return result;
    }

    std::string tidUpper = toUpperCopy(gameTid);

    // Check All-Versions pack update if installed
    int allPackId = stableCheatModId("all|" + tidUpper);
    auto allPackIt = installedMap.find(allPackId);
    if (allPackIt != installedMap.end()) {
        auto allPack = buildAllVersionsPack(tidUpper, token);
        if (!allPack.combinedFingerprint.empty() && allPack.combinedFingerprint != allPackIt->second) {
            result.updatedModIds.push_back(allPackId);
        }
    }

    const char* dirs[] = {"cheats", "cheats_gfx", "cheats_gbatemp"};
    for (const char* sourceDir : dirs) {
        if (token.stop_requested()) return result;
        std::map<std::string, std::vector<cheatSanitizer::CheatBlock>> mergedByBid;
        std::unordered_map<std::string, size_t> droppedByBid;
        std::string unusedAttr;
        bool anyOk = false;
        bool any404 = false;
        collectSourceDirCheats(sourceDir, tidUpper, false, mergedByBid, droppedByBid, unusedAttr, anyOk, any404, token);

        for (const auto& [bidUpper, blocks] : mergedByBid) {
            std::string extId = std::string(sourceDir) + "|" + tidUpper + "|" + bidUpper;
            int id = stableCheatModId(extId);
            auto it = installedMap.find(id);
            if (it == installedMap.end()) continue;

            auto serialized = serializeMergedBlocks(blocks, droppedByBid[bidUpper]);
            if (!serialized.fingerprint.empty() && serialized.fingerprint != it->second) {
                result.updatedModIds.push_back(id);
            }
        }
    }

    result.success = true;
    return result;
}
