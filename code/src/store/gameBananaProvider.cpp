/**
 * GameBananaProvider - Clean-room GameBanana public API v11 implementation (GPL-2.0)
 *
 * Uses libcurl (http.hpp) + yyjson with zero C++ exceptions and strict RAM bounds
 * for Nintendo Switch Full-RAM and Applet Mode stability.
 */

#include "store/gameBananaProvider.hpp"
#include "api/utils.hpp"
#include "store/tidMap.hpp"
#include "utils/format.hpp"
#include "utils/gameNacp.hpp"
#include "utils/http.hpp"
#include "utils/textClean.hpp"
#include "yyjson.h"

#include <algorithm>
#include <borealis/core/i18n.hpp>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <unordered_set>
#include <vector>

namespace {

constexpr const char* GB_API_BASE = "https://gamebanana.com/apiv11";
constexpr size_t MAX_SCREENSHOT_BYTES = 4 * 1024 * 1024; // 4 MB cap for Applet Mode RAM safety
constexpr size_t MAX_ICON_BYTES = 2 * 1024 * 1024;       // 2 MB cap for game icons
constexpr size_t MAX_PREVIEW_IMAGES = 2;                 // UI renders at most 2 screenshots

std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

/** @brief Lowercase ASCII fold for accent-insensitive search (e.g. "pokemon" matches "Pokémon") */
std::string foldForSearch(const std::string& s) {
    std::string ascii = textClean::sanitizeFat32Name(s, 0, true, false);
    if (ascii.empty()) return toLowerCopy(s);
    return toLowerCopy(ascii);
}

std::string jsonStr(yyjson_val* obj, const char* key) {
    if (!obj || !yyjson_is_obj(obj)) return "";
    yyjson_val* v = yyjson_obj_get(obj, key);
    const char* s = v ? yyjson_get_str(v) : nullptr;
    return s ? std::string(s) : "";
}

int64_t jsonInt64(yyjson_val* obj, const char* key, int64_t def = 0) {
    if (!obj || !yyjson_is_obj(obj)) return def;
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!v) return def;
    if (yyjson_is_int(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return static_cast<int64_t>(yyjson_get_uint(v));
    if (yyjson_is_str(v)) {
        const char* s = yyjson_get_str(v);
        if (s && *s) return std::strtoll(s, nullptr, 10);
    }
    return def;
}

std::string unixToIsoUtc(int64_t ts) {
    if (ts <= 0) return "";
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm utc{};
    if (!gmtime_r(&t, &utc)) return "";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
        utc.tm_hour, utc.tm_min, utc.tm_sec);
    return std::string(buf);
}

/** @brief Remove trademark symbols and extra spaces before GameBanana name lookup */
std::string cleanTitleForSearch(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        // Skip UTF-8 TM (E2 84 A2), (R) (C2 AE), (C) (C2 A9)
        if (c == 0xE2 && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x84 &&
            static_cast<unsigned char>(raw[i + 2]) == 0xA2) {
            i += 3;
            continue;
        }
        if (c == 0xC2 && i + 1 < raw.size() &&
            (static_cast<unsigned char>(raw[i + 1]) == 0xAE || static_cast<unsigned char>(raw[i + 1]) == 0xA9)) {
            i += 2;
            continue;
        }
        if (c == '\r' || c == '\n' || c == '\t') {
            out.push_back(' ');
            ++i;
            continue;
        }
        out.push_back(raw[i]);
        ++i;
    }

    // Collapse repeated spaces and trim
    std::string trimmed;
    bool prevSpace = true;
    for (char ch : out) {
        if (ch == ' ') {
            if (!prevSpace) trimmed.push_back(' ');
            prevSpace = true;
        } else {
            trimmed.push_back(ch);
            prevSpace = false;
        }
    }
    while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    return trimmed;
}

/** @brief Convert GameBanana HTML description to clean readable plain text */
std::string htmlToPlainText(const std::string& html) {
    if (html.empty()) return "";
    std::string out;
    out.reserve(html.size());

    size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            size_t end = html.find('>', i + 1);
            if (end == std::string::npos) break;
            std::string tag = toLowerCopy(html.substr(i + 1, end - i - 1));
            if (tag.rfind("br", 0) == 0 || tag.rfind("/p", 0) == 0 ||
                tag.rfind("/div", 0) == 0 || tag.rfind("/li", 0) == 0 ||
                tag.rfind("/h", 0) == 0) {
                if (!out.empty() && out.back() != '\n') out.push_back('\n');
            } else if (tag.rfind("li", 0) == 0) {
                if (!out.empty() && out.back() != '\n') out.push_back('\n');
                out += "• ";
            }
            i = end + 1;
            continue;
        }

        if (html[i] == '&') {
            size_t semi = html.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 8) {
                std::string ent = html.substr(i, semi - i + 1);
                if (ent == "&amp;") { out.push_back('&'); i = semi + 1; continue; }
                if (ent == "&lt;") { out.push_back('<'); i = semi + 1; continue; }
                if (ent == "&gt;") { out.push_back('>'); i = semi + 1; continue; }
                if (ent == "&quot;") { out.push_back('"'); i = semi + 1; continue; }
                if (ent == "&#39;" || ent == "&apos;") { out.push_back('\''); i = semi + 1; continue; }
                if (ent == "&nbsp;") { out.push_back(' '); i = semi + 1; continue; }
            }
        }

        if (html[i] != '\r') out.push_back(html[i]);
        ++i;
    }

    // Collapse >2 consecutive blank lines
    std::string cleaned;
    cleaned.reserve(out.size());
    int newlines = 0;
    for (char c : out) {
        if (c == '\n') {
            if (newlines < 2) cleaned.push_back('\n');
            newlines++;
        } else {
            newlines = 0;
            cleaned.push_back(c);
        }
    }
    while (!cleaned.empty() && (cleaned.front() == '\n' || cleaned.front() == ' ')) cleaned.erase(cleaned.begin());
    while (!cleaned.empty() && (cleaned.back() == '\n' || cleaned.back() == ' ')) cleaned.pop_back();
    return cleaned;
}

/** @brief Map GameBanana root category name to NX-Mod-Manager local modType icon key */
std::string mapCategoryToModType(const std::string& catName) {
    std::string low = toLowerCopy(catName);
    if (low.find("skin") != std::string::npos || low.find("character") != std::string::npos || low.find("model") != std::string::npos) return "skin";
    if (low.find("ui") != std::string::npos || low.find("gui") != std::string::npos || low.find("hud") != std::string::npos || low.find("menu") != std::string::npos) return "ui";
    if (low.find("sound") != std::string::npos || low.find("music") != std::string::npos || low.find("audio") != std::string::npos || low.find("voice") != std::string::npos) return "music";
    if (low.find("graphic") != std::string::npos || low.find("texture") != std::string::npos || low.find("visual") != std::string::npos || low.find("shader") != std::string::npos) return "graphics";
    if (low.find("fps") != std::string::npos || low.find("perf") != std::string::npos || low.find("optim") != std::string::npos) return "performance";
    if (low.find("translat") != std::string::npos || low.find("lang") != std::string::npos) return "translation";
    if (low.find("cheat") != std::string::npos) return "cheat";
    if (low.find("gameplay") != std::string::npos || low.find("mechanic") != std::string::npos || low.find("stage") != std::string::npos || low.find("overhaul") != std::string::npos) return "feature";
    return "other";
}

std::string mapSortParam(const std::string& sort) {
    if (sort == "download") return "Generic_MostDownloaded";
    if (sort == "like") return "Generic_MostLiked";
    return "Generic_Newest";
}

http::Response gbGet(const std::string& url, std::stop_token token) {
    http::Request req;
    req.method = http::Method::Get;
    req.url = url;
    req.token = token;
    api::utils::addHeader(req.headers, "Accept", "application/json");
    return http::requestToMemory(req);
}

/** @brief Download image bytes with strict RAM cap */
http::Response downloadImageCapped(const std::string& url, size_t maxBytes, std::stop_token token) {
    http::Request req;
    req.method = http::Method::Get;
    req.url = url;
    req.token = token;

    std::vector<uint8_t> buffer;
    bool overflow = false;
    auto resp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
        if (buffer.size() + size > maxBytes) {
            overflow = true;
            return false;
        }
        buffer.insert(buffer.end(), data, data + size);
        return true;
    });

    if (overflow) {
        resp.networkCode = -1;
        resp.body.clear();
        return resp;
    }
    resp.body = std::move(buffer);
    return resp;
}

/** @brief Inspect a GameBanana _aArchiveFileTree JSON object iteratively (no deep recursion) */
void analyzeArchiveTree(yyjson_val* treeRoot, api::mod::StoreFileInfo& file) {
    if (!treeRoot || (!yyjson_is_obj(treeRoot) && !yyjson_is_arr(treeRoot))) return;

    std::vector<yyjson_val*> stack;
    stack.push_back(treeRoot);
    int visited = 0;
    constexpr int MAX_NODES = 4000;

    auto inspectToken = [&](const std::string& rawName) {
        std::string low = toLowerCopy(rawName);
        if (low == "romfs" || low == "romfslite" || low == "romfs.bin") {
            file.hasRomfs = true;
        } else if (low == "exefs") {
            file.hasExefs = true;
        } else if (low == "exefs_patches" || low == "nro_patches") {
            file.hasExefsPatches = true;
        } else if (low == "cheats") {
            file.hasCheats = true;
        } else if (low == "ultimate" || low == "arcropolis" || low == "fighter" || low == "ui_chara_db.prc") {
            file.hasArcropolis = true;
        } else if (low.size() >= 7 && low.compare(low.size() - 7, 7, ".pchtxt") == 0) {
            file.hasPchtxt = true;
        } else if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".ips") == 0) {
            file.hasExefsPatches = true;
        }
    };

    while (!stack.empty() && visited < MAX_NODES) {
        yyjson_val* cur = stack.back();
        stack.pop_back();
        visited++;

        if (yyjson_is_obj(cur)) {
            size_t idx, max;
            yyjson_val* k;
            yyjson_val* v;
            yyjson_obj_foreach(cur, idx, max, k, v) {
                const char* ks = yyjson_get_str(k);
                if (ks) inspectToken(ks);
                if (yyjson_is_str(v)) {
                    const char* vs = yyjson_get_str(v);
                    if (vs) inspectToken(vs);
                } else if (yyjson_is_obj(v) || yyjson_is_arr(v)) {
                    stack.push_back(v);
                }
            }
        } else if (yyjson_is_arr(cur)) {
            size_t idx, max;
            yyjson_val* item;
            yyjson_arr_foreach(cur, idx, max, item) {
                if (yyjson_is_str(item)) {
                    const char* vs = yyjson_get_str(item);
                    if (vs) inspectToken(vs);
                } else if (yyjson_is_obj(item) || yyjson_is_arr(item)) {
                    stack.push_back(item);
                }
            }
        }
    }

    std::string summary;
    auto addTag = [&](const char* tag) {
        if (!summary.empty()) summary += " ";
        summary += tag;
    };
    if (file.hasRomfs) addTag("[romfs]");
    if (file.hasExefs) addTag("[exefs]");
    if (file.hasExefsPatches) addTag("[patches]");
    if (file.hasPchtxt) addTag("[pchtxt->IPS]");
    if (file.hasCheats) addTag("[cheats]");
    if (file.hasArcropolis) addTag("[ARCropolis]");
    file.compatibilitySummary = std::move(summary);
    file.structureChecked = true;
}

} // namespace

std::string GameBananaProvider::displayName() const {
    return brls::getStr("page/storeGameList/sourceGameBanana");
}

int GameBananaProvider::searchGameBananaIdByName(const std::string& englishName, std::stop_token token) {
    std::string cleaned = cleanTitleForSearch(englishName);
    if (cleaned.empty() || token.stop_requested()) return 0;

    std::string escaped = http::escape(cleaned);

    // 1. Exact/name-match search endpoint (prefer Switch platform disambiguation)
    auto tryQuery = [&](const std::string& url, bool preferSwitch) -> int {
        auto resp = gbGet(url, token);
        if (token.stop_requested() || !api::utils::isOk(resp)) return 0;

        yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
        if (!doc) return 0;

        int foundId = 0;
        yyjson_val* root = yyjson_doc_get_root(doc);
        yyjson_val* records = root ? yyjson_obj_get(root, "_aRecords") : nullptr;
        if (records && yyjson_is_arr(records)) {
            int firstId = 0;
            size_t idx, max;
            yyjson_val* rec;
            yyjson_arr_foreach(records, idx, max, rec) {
                int id = static_cast<int>(jsonInt64(rec, "_idRow", 0));
                if (id <= 0) continue;
                if (firstId == 0) firstId = id;
                if (preferSwitch) {
                    std::string name = toLowerCopy(jsonStr(rec, "_sName"));
                    if (name.find("switch") != std::string::npos) {
                        foundId = id;
                        break;
                    }
                }
            }
            if (foundId == 0) foundId = firstId;
        }

        yyjson_doc_free(doc);
        return foundId;
    };

    int gbId = tryQuery(std::string(GB_API_BASE) + "/Util/Game/NameMatch?_sName=" + escaped, true);
    if (gbId > 0 || token.stop_requested()) return gbId;

    // Retry with ASCII-folded title (e.g. "Pokémon" -> "Pokemon")
    std::string folded = textClean::sanitizeFat32Name(cleaned, 0, true, false);
    if (!folded.empty() && folded != cleaned) {
        gbId = tryQuery(std::string(GB_API_BASE) + "/Util/Game/NameMatch?_sName=" + http::escape(folded), true);
        if (gbId > 0 || token.stop_requested()) return gbId;
    }

    gbId = tryQuery(std::string(GB_API_BASE) + "/Util/Search/Results?_sModelName=Game&_sOrder=best_match&_sSearchString=" + escaped + "%20%28Switch%29", false);
    if (gbId > 0 || token.stop_requested()) return gbId;

    return tryQuery(std::string(GB_API_BASE) + "/Util/Search/Results?_sModelName=Game&_sOrder=best_match&_sSearchString=" + escaped, true);
}

int GameBananaProvider::resolveGameBananaId(const std::string& gameTid, const std::string& gameNameHint, std::stop_token token) {
    auto& tidMap = TidMapCache::instance();
    tidMap.ensureLoaded(token);

    if (auto entry = tidMap.findByTid(gameTid)) {
        if (entry->gamebananaId > 0) return entry->gamebananaId;
    }

    // Fallback: resolve English title via libnx (ns) and search GameBanana
    std::string englishName;
    uint64_t appId = format::appIdFromHex(gameTid);
    if (appId != 0) englishName = gameNacp::getEnglishName(appId);
    if (englishName.empty()) englishName = gameNameHint;
    if (englishName.empty()) return 0;

    int gbId = searchGameBananaIdByName(englishName, token);
    if (gbId > 0) {
        tidMap.cacheResolved(gameTid, gbId, englishName);
    }
    return gbId;
}

std::string GameBananaProvider::fetchGameImageUrl(int gbId, std::stop_token token) {
    if (gbId <= 0) return "";
    {
        std::lock_guard lock(m_cacheMutex);
        auto it = m_gameImageUrlCache.find(gbId);
        if (it != m_gameImageUrlCache.end()) return it->second;
    }

    auto resp = gbGet(std::string(GB_API_BASE) + "/Game/" + std::to_string(gbId) + "/ProfilePage", token);
    if (token.stop_requested() || !api::utils::isOk(resp)) return "";

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) return "";

    std::string imageUrl;
    yyjson_val* root = yyjson_doc_get_root(doc);
    // Prefer _sIconUrl if present, otherwise first image in _aPreviewMedia._aImages
    imageUrl = jsonStr(root, "_sIconUrl");
    if (imageUrl.empty()) {
        yyjson_val* media = root ? yyjson_obj_get(root, "_aPreviewMedia") : nullptr;
        yyjson_val* images = media ? yyjson_obj_get(media, "_aImages") : nullptr;
        if (images && yyjson_is_arr(images)) {
            size_t idx, max;
            yyjson_val* img;
            yyjson_arr_foreach(images, idx, max, img) {
                std::string directUrl = jsonStr(img, "_sUrl");
                if (!directUrl.empty()) {
                    imageUrl = std::move(directUrl);
                    break;
                }
                std::string baseUrl = jsonStr(img, "_sBaseUrl");
                std::string file = jsonStr(img, "_sFile220");
                if (file.empty()) file = jsonStr(img, "_sFile");
                if (!baseUrl.empty() && !file.empty()) {
                    imageUrl = baseUrl + "/" + file;
                    break;
                }
            }
        }
    }
    yyjson_doc_free(doc);

    if (!imageUrl.empty()) {
        std::lock_guard lock(m_cacheMutex);
        m_gameImageUrlCache[gbId] = imageUrl;
    }
    return imageUrl;
}

api::game::GameListResult GameBananaProvider::fetchGameList(
    int page,
    int limit,
    const std::string& keyword,
    StoreGameFilter filter,
    const std::vector<uint64_t>& installedTids,
    std::stop_token token) {
    api::game::GameListResult result;
    if (token.stop_requested()) return result;

    auto& tidMap = TidMapCache::instance();
    tidMap.ensureLoaded(token);
    if (token.stop_requested()) return result;

    std::unordered_set<std::string> installedSet;
    for (uint64_t id : installedTids) installedSet.insert(format::appIdHex(id));

    std::vector<api::game::GameList> combined;
    std::unordered_set<std::string> seenTids;

    // 1. Add installed games first (unless filtering NotInstalled)
    if (filter != StoreGameFilter::NotInstalled) {
        for (uint64_t appId : installedTids) {
            if (token.stop_requested()) return {};
            std::string tid = format::appIdHex(appId);
            if (!seenTids.insert(tid).second) continue;

            std::string name;
            if (auto mapped = tidMap.findByTid(tid)) {
                name = mapped->name;
            }
            if (name.empty()) {
                auto meta = gameNacp::getGameNACP(appId);
                name = !meta.name.empty() ? meta.name : gameNacp::getEnglishName(appId);
            }
            if (name.empty()) name = tid;

            api::game::GameList g;
            g.gameTid = tid;
            g.gameName = std::move(name);
            g.modCount = 0;
            g.lastUpdate = "GameBanana";
            g.installed = true;
            combined.push_back(std::move(g));
        }
    }

    // 2. Add curated tid_map.json games (unless filtering Installed)
    if (filter != StoreGameFilter::Installed) {
        for (const auto& entry : tidMap.allEntries()) {
            if (token.stop_requested()) return {};
            bool isInstalled = installedSet.count(entry.tid) > 0;
            if (filter == StoreGameFilter::NotInstalled && isInstalled) continue;
            if (!seenTids.insert(entry.tid).second) continue;

            api::game::GameList g;
            g.gameTid = entry.tid;
            g.gameName = entry.name;
            g.modCount = 0;
            g.lastUpdate = "GameBanana";
            g.installed = isInstalled;
            combined.push_back(std::move(g));
        }
    }

    // 3. Apply accent-insensitive keyword filter
    std::string lowerKw = foldForSearch(keyword);
    std::vector<api::game::GameList> filtered;
    for (auto& g : combined) {
        if (!lowerKw.empty()) {
            if (foldForSearch(g.gameName).find(lowerKw) == std::string::npos &&
                toLowerCopy(g.gameTid).find(lowerKw) == std::string::npos) {
                continue;
            }
        }
        filtered.push_back(std::move(g));
    }

    // 4. Paginate
    result.success = true;
    result.total = static_cast<int>(filtered.size());
    int start = (page - 1) * limit;
    if (start < 0) start = 0;
    for (int i = start; i < static_cast<int>(filtered.size()) && i < start + limit; ++i) {
        result.list.push_back(std::move(filtered[i]));
    }
    return result;
}

api::game::NameResult GameBananaProvider::fetchGameName(const std::string& tid, std::stop_token token) {
    auto& tidMap = TidMapCache::instance();
    tidMap.ensureLoaded(token);
    if (auto entry = tidMap.findByTid(tid)) {
        if (!entry->name.empty()) return {true, "", entry->name};
    }

    uint64_t appId = format::appIdFromHex(tid);
    if (appId != 0) {
        std::string name = gameNacp::getEnglishName(appId);
        if (!name.empty()) return {true, "", std::move(name)};
    }
    return {false, brls::getStr("other/api/gameNotFound"), ""};
}

api::game::IconResult GameBananaProvider::fetchGameIcon(
    const std::string& gameTid,
    const api::game::IconCacheValidator&,
    std::stop_token token) {
    api::game::IconResult result;

    // 1. Installed game -> local Switch NACP JPEG icon
    uint64_t appId = format::appIdFromHex(gameTid);
    if (appId != 0) {
        auto meta = gameNacp::getGameNACP(appId);
        if (!meta.icon.empty()) {
            result.success = true;
            result.hasData = true;
            result.data = std::move(meta.icon);
            return result;
        }
    }

    // 2. Non-installed game -> GameBanana game profile icon/thumbnail
    int gbId = resolveGameBananaId(gameTid, "", token);
    if (gbId <= 0 || token.stop_requested()) return result;

    std::string imgUrl = fetchGameImageUrl(gbId, token);
    if (imgUrl.empty() || token.stop_requested()) return result;

    auto resp = downloadImageCapped(imgUrl, MAX_ICON_BYTES, token);
    if (token.stop_requested() || !api::utils::isOk(resp) || resp.body.empty()) return result;

    result.success = true;
    result.hasData = true;
    result.data = std::move(resp.body);
    return result;
}

StoreCategoryListResult GameBananaProvider::fetchCategories(
    const std::string& gameTid,
    const std::string& gameNameHint,
    std::stop_token token) {
    StoreCategoryListResult result;
    int gbId = resolveGameBananaId(gameTid, gameNameHint, token);
    if (gbId <= 0) {
        result.success = true;
        return result;
    }

    auto resp = gbGet(std::string(GB_API_BASE) + "/Game/" + std::to_string(gbId) + "/ProfilePage", token);
    if (token.stop_requested() || !api::utils::isOk(resp)) {
        result.error = api::utils::responseErrorMessage(resp);
        return result;
    }

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* cats = root ? yyjson_obj_get(root, "_aModRootCategories") : nullptr;
    if (cats && yyjson_is_arr(cats)) {
        size_t idx, max;
        yyjson_val* item;
        yyjson_arr_foreach(cats, idx, max, item) {
            int64_t rowId = jsonInt64(item, "_idRow", 0);
            std::string name = jsonStr(item, "_sName");
            if (rowId > 0 && !name.empty()) {
                result.categories.push_back({std::to_string(rowId), std::move(name)});
            }
        }
    }

    yyjson_doc_free(doc);
    result.success = true;
    return result;
}

api::mod::ModListResult GameBananaProvider::fetchModList(const StoreModQuery& query, std::stop_token token) {
    api::mod::ModListResult result;
    result.gameTid = query.gameTid;
    result.gameName = query.gameNameHint;

    int gbId = resolveGameBananaId(query.gameTid, query.gameNameHint, token);
    if (token.stop_requested()) return result;
    if (gbId <= 0) {
        result.success = true;
        result.total = 0;
        return result;
    }

    int perPage = std::clamp(query.limit, 1, 50);
    std::string sortParam = mapSortParam(query.sort);
    std::string url;

    if (!query.keyword.empty()) {
        // Subfeed supports _sName search but rejects Generic_* _sSort values with HTTP 400
        url = std::string(GB_API_BASE) + "/Game/" + std::to_string(gbId) +
              "/Subfeed?_nPage=" + std::to_string(query.page) +
              "&_nPerpage=" + std::to_string(perPage) +
              "&_sName=" + http::escape(query.keyword) +
              "&_csvModelInclusions=Mod";
    } else if (!query.categoryId.empty()) {
        url = std::string(GB_API_BASE) + "/Mod/Index?_nPerpage=" + std::to_string(perPage) +
              "&_nPage=" + std::to_string(query.page) +
              "&_aFilters%5BGeneric_Category%5D=" + http::escape(query.categoryId) +
              "&_sSort=" + sortParam;
    } else {
        url = std::string(GB_API_BASE) + "/Mod/Index?_nPerpage=" + std::to_string(perPage) +
              "&_nPage=" + std::to_string(query.page) +
              "&_aFilters%5BGeneric_Game%5D=" + std::to_string(gbId) +
              "&_sSort=" + sortParam;
    }

    auto resp = gbGet(url, token);
    if (token.stop_requested()) return result;
    if (!api::utils::isOk(resp)) {
        result.error = api::utils::responseErrorMessage(resp);
        return result;
    }

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* meta = root ? yyjson_obj_get(root, "_aMetadata") : nullptr;
    yyjson_val* records = root ? yyjson_obj_get(root, "_aRecords") : nullptr;

    result.total = static_cast<int>(jsonInt64(meta, "_nRecordCount", 0));

    if (records && yyjson_is_arr(records)) {
        size_t idx, max;
        yyjson_val* rec;
        yyjson_arr_foreach(records, idx, max, rec) {
            std::string modelName = jsonStr(rec, "_sModelName");
            if (!modelName.empty() && modelName != "Mod") continue;

            int modId = static_cast<int>(jsonInt64(rec, "_idRow", 0));
            if (modId <= 0) continue;

            api::mod::ModList mod;
            mod.modId = modId;
            mod.externalId = std::to_string(modId);
            mod.providerKey = providerKey();
            mod.modName = jsonStr(rec, "_sName");
            mod.modVersion = jsonStr(rec, "_sVersion");

            yyjson_val* rootCat = yyjson_obj_get(rec, "_aRootCategory");
            std::string catName = jsonStr(rootCat, "_sName");
            mod.categoryName = catName;
            mod.modType = mapCategoryToModType(catName);
            mod.gameVersion = catName.empty() ? "0" : catName;

            yyjson_val* submitter = yyjson_obj_get(rec, "_aSubmitter");
            mod.author = jsonStr(submitter, "_sName");
            mod.authorLink = jsonStr(submitter, "_sProfileUrl");
            if (mod.authorLink.empty()) mod.authorLink = jsonStr(rec, "_sProfileUrl");

            mod.likeCount = static_cast<int>(jsonInt64(rec, "_nLikeCount", 0));
            mod.downloadCount = static_cast<int>(jsonInt64(rec, "_nDownloadCount", jsonInt64(rec, "_nViewCount", 0)));

            int64_t ts = jsonInt64(rec, "_tsDateModified", 0);
            if (ts <= 0) ts = jsonInt64(rec, "_tsDateAdded", 0);
            mod.uploadTime = unixToIsoUtc(ts);

            result.list.push_back(std::move(mod));
        }
    }

    if (result.total == 0 && !result.list.empty()) {
        result.total = static_cast<int>(result.list.size());
    }

    yyjson_doc_free(doc);
    result.success = true;
    return result;
}

api::mod::ModDetailResult GameBananaProvider::fetchModDetail(const StoreModDetailRequest& request, std::stop_token token) {
    api::mod::ModDetailResult result;
    std::string idStr = !request.externalId.empty() ? request.externalId : std::to_string(request.modId);
    if (idStr.empty() || idStr == "0") {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    auto resp = gbGet(std::string(GB_API_BASE) + "/Mod/" + idStr + "/ProfilePage", token);
    if (token.stop_requested()) return result;
    if (!api::utils::isOk(resp)) {
        result.error = api::utils::responseErrorMessage(resp);
        return result;
    }

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) {
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        result.error = api::utils::getParseErrorMessage();
        return result;
    }

    auto& d = result.detail;
    d.modId = static_cast<int>(jsonInt64(root, "_idRow", request.modId));
    d.externalId = std::to_string(d.modId);
    d.providerKey = providerKey();
    d.gameTid = request.gameTid;
    d.gameName = request.gameNameHint;

    yyjson_val* gameObj = yyjson_obj_get(root, "_aGame");
    d.gameNameEn = jsonStr(gameObj, "_sName");
    if (d.gameName.empty()) d.gameName = d.gameNameEn;

    d.modName = jsonStr(root, "_sName");
    d.modVersion = jsonStr(root, "_sVersion");
    d.profileUrl = jsonStr(root, "_sProfileUrl");
    d.description = htmlToPlainText(jsonStr(root, "_sText"));

    yyjson_val* catObj = yyjson_obj_get(root, "_aCategory");
    if (!catObj) catObj = yyjson_obj_get(root, "_aSuperCategory");
    d.categoryName = jsonStr(catObj, "_sName");
    d.modType = mapCategoryToModType(d.categoryName);
    d.gameVersion = "0";

    yyjson_val* submitter = yyjson_obj_get(root, "_aSubmitter");
    d.author = jsonStr(submitter, "_sName");
    d.authorLink = jsonStr(submitter, "_sProfileUrl");
    if (d.authorLink.empty()) d.authorLink = d.profileUrl;

    d.likeCount = static_cast<int>(jsonInt64(root, "_nLikeCount", 0));
    d.downloadCount = static_cast<int>(jsonInt64(root, "_nDownloadCount", jsonInt64(root, "_nViewCount", 0)));

    int64_t ts = jsonInt64(root, "_tsDateModified", 0);
    if (ts <= 0) ts = jsonInt64(root, "_tsDateAdded", 0);
    d.uploadTime = unixToIsoUtc(ts);

    // Extract up to MAX_PREVIEW_IMAGES screenshots (preferring _sFile530 thumbnail to save RAM in Applet Mode)
    yyjson_val* media = yyjson_obj_get(root, "_aPreviewMedia");
    yyjson_val* images = media ? yyjson_obj_get(media, "_aImages") : nullptr;
    if (images && yyjson_is_arr(images)) {
        size_t idx, max;
        yyjson_val* img;
        yyjson_arr_foreach(images, idx, max, img) {
            if (d.screenshotUrls.size() >= MAX_PREVIEW_IMAGES) break;
            std::string baseUrl = jsonStr(img, "_sBaseUrl");
            if (baseUrl.empty()) baseUrl = "https://images.gamebanana.com/img/ss/mods";
            std::string file = jsonStr(img, "_sFile530");
            if (file.empty()) file = jsonStr(img, "_sFile220");
            if (file.empty()) file = jsonStr(img, "_sFile");
            if (!file.empty()) {
                d.screenshotUrls.push_back(baseUrl + "/" + file);
            }
        }
    }

    // Extract downloadable files
    yyjson_val* files = yyjson_obj_get(root, "_aFiles");
    if (files && yyjson_is_arr(files)) {
        size_t idx, max;
        yyjson_val* f;
        yyjson_arr_foreach(files, idx, max, f) {
            api::mod::StoreFileInfo info;
            int64_t fId = jsonInt64(f, "_idRow", 0);
            info.fileId = fId > 0 ? std::to_string(fId) : "";
            info.fileName = jsonStr(f, "_sFile");
            info.downloadUrl = jsonStr(f, "_sDownloadUrl");
            info.fileSize = jsonInt64(f, "_nFilesize", 0);
            info.checksum = jsonStr(f, "_sMd5Checksum");
            info.dateAdded = unixToIsoUtc(jsonInt64(f, "_tsDateAdded", 0));
            info.description = htmlToPlainText(jsonStr(f, "_sDescription"));

            if (!info.downloadUrl.empty()) {
                if (d.fileSize == 0 && info.fileSize > 0) d.fileSize = info.fileSize;
                if (d.fileCrc32.empty() && !info.checksum.empty()) d.fileCrc32 = info.checksum.substr(0, std::min<size_t>(info.checksum.size(), 8));
                d.files.push_back(std::move(info));
            }
        }
    }

    // Build changelog if updates exist
    yyjson_val* updates = yyjson_obj_get(root, "_aUpdates");
    if (updates && yyjson_is_arr(updates)) {
        size_t idx, max;
        yyjson_val* upd;
        std::string log;
        yyjson_arr_foreach(updates, idx, max, upd) {
            std::string title = jsonStr(upd, "_sTitle");
            std::string ver = jsonStr(upd, "_sVersion");
            std::string text = htmlToPlainText(jsonStr(upd, "_sText"));
            if (!log.empty()) log += "\n\n";
            if (!ver.empty()) log += "[" + ver + "] ";
            if (!title.empty()) log += title + "\n";
            if (!text.empty()) log += text;
        }
        d.changelog = std::move(log);
    }

    yyjson_doc_free(doc);
    result.success = true;
    return result;
}

bool GameBananaProvider::inspectFileStructure(api::mod::StoreFileInfo& file, std::stop_token token) {
    if (file.fileId.empty() || token.stop_requested()) return false;

    auto resp = gbGet(std::string(GB_API_BASE) + "/File/" + file.fileId, token);
    if (token.stop_requested() || !api::utils::isOk(resp)) {
        file.structureChecked = true;
        return false;
    }

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) {
        file.structureChecked = true;
        return false;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* tree = root ? yyjson_obj_get(root, "_aArchiveFileTree") : nullptr;
    if (!tree && root) {
        yyjson_val* meta = yyjson_obj_get(root, "_aMetadata");
        if (meta) tree = yyjson_obj_get(meta, "_aArchiveFileTree");
    }

    if (tree) {
        analyzeArchiveTree(tree, file);
    } else {
        file.structureChecked = true;
    }

    yyjson_doc_free(doc);
    return file.hasRomfs || file.hasExefs || file.hasExefsPatches || file.hasCheats || file.hasArcropolis || file.hasPchtxt;
}

api::mod::ScreenshotResult GameBananaProvider::fetchScreenshot(const std::string& imageUrl, std::stop_token token) {
    if (imageUrl.empty() || token.stop_requested()) return {};
    auto resp = downloadImageCapped(imageUrl, MAX_SCREENSHOT_BYTES, token);
    if (token.stop_requested() || !api::utils::isOk(resp) || resp.body.empty()) return {};
    return {true, "", std::move(resp.body)};
}

api::ApiResult GameBananaProvider::downloadModFile(
    const api::mod::StoreFileInfo& file,
    const std::string& destPath,
    DownloadProgressCallback progress,
    std::stop_token token) {
    if (file.downloadUrl.empty()) {
        return {false, brls::getStr("other/api/modDownloadFailed")};
    }

    auto resp = api::utils::downloadToFile(file.downloadUrl, destPath, progress, token);
    if (api::utils::isOk(resp)) return {true, ""};
    if (resp.cancelled) return {false, ""};
    return {false, brls::getStr("other/api/modDownloadFailed")};
}

api::mod::ModUpdateCheckResult GameBananaProvider::checkModUpdates(
    const std::string&,
    const std::string&,
    std::stop_token) {
    // Batch CRC32 update polling is not supported on GameBanana's public API;
    // updates are checked when viewing a mod's detail page.
    api::mod::ModUpdateCheckResult result;
    result.success = true;
    return result;
}
