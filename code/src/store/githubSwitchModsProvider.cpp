/**
 * GitHubSwitchModsProvider - Clean-room GitHub Switch Mods store provider (GPL-2.0)
 *
 * Supports:
 *  - cucholix/NX-IPS-romfs-compilation (MIT License)
 *  - theboy181/switch-ptchtxt-mods
 *  - Kenji-NX/switch-pchtxt-mods
 *  - StevensND/switch-port-mods and StevensND/ue4-emuswitch-60fps
 *
 * Zero C++ exceptions, ETag + SD disk tree cache, RFC 3986 URL encoding for
 * raw.githubusercontent.com downloads, and strict RAM caps for Nintendo Switch
 * Full-RAM and Applet Mode stability.
 */

#include "store/githubSwitchModsProvider.hpp"
#include "api/utils.hpp"
#include "common/config.hpp"
#include "store/patchRepoPath.hpp"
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
#include <cstdlib>
#include <map>
#include <set>
#include <unordered_set>

namespace {

constexpr size_t MAX_TREE_JSON_BYTES = 1 * 1024 * 1024;  // 1 MB RAM cap for git tree JSON
constexpr size_t MAX_DESC_TEXT_BYTES = 64 * 1024;        // 64 KB RAM cap for description.txt
constexpr size_t MAX_DESC_CACHE_ITEMS = 8;
constexpr size_t DOWNLOAD_IO_BUFFER_BYTES = 64 * 1024;
constexpr auto TREE_REFRESH_INTERVAL = std::chrono::minutes(15); // Auto-revalidate upstream repo tree via ETag (0 quota on 304)

/** @brief Everything that differs between the GitHub sources */
struct SourceInfo {
    const char* key;         // Provider key saved with downloaded mods; also prefixes their IDs, so never rename it
    const char* nameKey;     // i18n key of the display name
    const char* repo;
    const char* branch;
    const char* url;
    const char* cacheName;   // SD cache file stem
    const char* idPrefix;
    const char* author;
    const char* gameListTag;
};

const SourceInfo& sourceInfo(StoreProviderId id) {
    static const SourceInfo cucholix = {
        "github_cucholix", "page/storeGameList/sourceCucholix", config::cucholixRepo, config::cucholixBranch,
        config::cucholixGithubUrl, "cucholix_tree", "cucholix", "cucholix & Community", "cucholix (MIT)"};
    static const SourceInfo theboy181 = {
        "github_theboy181", "page/storeGameList/sourceTheBoy181", config::theboy181Repo, config::theboy181Branch,
        config::theboy181GithubUrl, "theboy181_tree", "theboy181", "theboy181", "theboy181"};
    static const SourceInfo kenjiNx = {
        "github_kenjinx", "page/storeGameList/sourceKenjiNx", config::kenjiNxRepo, config::kenjiNxBranch,
        config::kenjiNxGithubUrl, "kenjinx_tree", "kenjinx", "KeatonTheBot", "KeatonTheBot"};
    static const SourceInfo stevensNd = {
        "github_stevensnd", "page/storeGameList/sourceStevensNd", config::stevensNdRepo, config::stevensNdBranch,
        config::stevensNdGithubUrl, "stevensnd_tree", "stevensnd", "StevensND", "StevensND"};
    static const SourceInfo stevensNdUnreal = {
        "github_stevensnd_ue", "page/storeGameList/sourceStevensNdUnreal", config::stevensNdUnrealRepo, config::stevensNdUnrealBranch,
        config::stevensNdUnrealGithubUrl, "stevensnd_ue_tree", "stevensnd_ue", "StevensND", "StevensND"};
    switch (id) {
        case StoreProviderId::CucholixMods: return cucholix;
        case StoreProviderId::KenjiNxMods: return kenjiNx;
        case StoreProviderId::StevensNdMods: return stevensNd;
        case StoreProviderId::StevensNdUnrealMods: return stevensNdUnreal;
        default: return theboy181;
    }
}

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

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (str.size() < suffix.size()) return false;
    size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool startsWithIgnoreCase(const std::string& str, const std::string& prefix) {
    if (str.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

/** @brief Normalize a game title to compact lowercase ASCII for cross-region fuzzy matching */
std::string normalizeTitleKey(const std::string& s) {
    std::string ascii = textClean::sanitizeFat32Name(s, 0, true, false);
    const std::string& src = ascii.empty() ? s : ascii;
    std::string out;
    out.reserve(src.size());
    bool prevSpace = true;
    for (unsigned char c : src) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            prevSpace = false;
        } else if (c == '&') {
            if (!prevSpace) out.push_back(' ');
            out += "and";
            prevSpace = false;
        } else if (!prevSpace) {
            out.push_back(' ');
            prevSpace = true;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string compactAlnum(const std::string& norm) {
    std::string out;
    out.reserve(norm.size());
    for (char c : norm) {
        if (c != ' ') out.push_back(c);
    }
    return out;
}

bool isValidHexTid16(const std::string& s) {
    if (s.size() != 16) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

std::string stripTidBrackets(std::string seg) {
    // Some repo folders carry stray spaces: "[01007820196A6000] "
    while (!seg.empty() && seg.back() == ' ') seg.pop_back();
    while (!seg.empty() && seg.front() == ' ') seg.erase(0, 1);
    if (seg.size() == 18 && seg.front() == '[' && seg.back() == ']') {
        return toUpperCopy(seg.substr(1, 16));
    }
    if (seg.size() == 16) {
        return toUpperCopy(seg);
    }
    return "";
}

uint32_t fnv1a32(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

int stableModId(const std::string& key) {
    uint32_t h = fnv1a32(key) & 0x7FFFFFFFu;
    return h == 0 ? 1 : static_cast<int>(h);
}

std::string hexHash8(const std::string& s) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", fnv1a32(s));
    return std::string(buf);
}

/** @brief RFC 3986 percent-encoding of each path segment while preserving '/' separators */
std::string encodeGitHubPath(const std::string& relPath) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(relPath.size() + 16);
    for (unsigned char c : relPath) {
        if (c == '/' ||
            (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string rawGithubUrl(const std::string& repo, const std::string& branch, const std::string& relPath) {
    return "https://raw.githubusercontent.com/" + repo + "/" + branch + "/" + encodeGitHubPath(relPath);
}

std::string githubTreeWebUrl(const std::string& repo, const std::string& branch, const std::string& relFolder) {
    return "https://github.com/" + repo + "/tree/" + branch + "/" + encodeGitHubPath(relFolder);
}

std::string getResponseHeader(const http::Response& resp, const std::string& lowerName) {
    for (const auto& h : resp.headers) {
        if (toLowerCopy(h.name) == lowerName) return h.value;
    }
    return "";
}

std::string trimCopy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

/** @brief Natural order ("1.10" after "1.9"): <0, 0 or >0 */
int compareVersions(const std::string& a, const std::string& b) {
    auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (isDigit(a[i]) && isDigit(b[j])) {
            while (i < a.size() && a[i] == '0') i++;
            while (j < b.size() && b[j] == '0') j++;
            size_t si = i, sj = j;
            while (i < a.size() && isDigit(a[i])) i++;
            while (j < b.size() && isDigit(b[j])) j++;
            if (i - si != j - sj) return (i - si) < (j - sj) ? -1 : 1;
            int c = a.compare(si, i - si, b, sj, j - sj);
            if (c != 0) return c;
        } else {
            if (a[i] != b[j]) return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]) ? -1 : 1;
            i++;
            j++;
        }
    }
    if (i < a.size()) return 1;
    return j < b.size() ? -1 : 0;
}

/** @brief Parse multi-volume RAR suffix ".part01.rar" / ".part1.rar"; returns part number (>0) and stem */
int parseRarPartNumber(const std::string& fileName, std::string& outStem) {
    std::string low = toLowerCopy(fileName);
    if (!endsWithIgnoreCase(low, ".rar")) return 0;
    size_t partPos = low.rfind(".part");
    if (partPos == std::string::npos) return 0;
    size_t numStart = partPos + 5;
    size_t dotRar = low.size() - 4;
    if (numStart >= dotRar) return 0;
    for (size_t i = numStart; i < dotRar; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(low[i]))) return 0;
    }
    int num = std::atoi(low.substr(numStart, dotRar - numStart).c_str());
    if (num <= 0) return 0;
    outStem = fileName.substr(0, partPos);
    return num;
}

/** @brief Extract version string from cucholix filename like "release_1.0.4.rar" or "1.0.4.pchtxt" */
std::string extractVersionFromFileName(const std::string& fileName) {
    std::string stem = fileName;
    auto dot = stem.rfind('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    // Strip .partXX if present
    auto partPos = toLowerCopy(stem).rfind(".part");
    if (partPos != std::string::npos) stem = stem.substr(0, partPos);

    if (startsWithIgnoreCase(stem, "release_")) stem = stem.substr(8);
    else if (startsWithIgnoreCase(stem, "release-")) stem = stem.substr(8);
    else if (startsWithIgnoreCase(stem, "release ")) stem = stem.substr(8);

    stem = trimCopy(stem);
    if (!stem.empty() && (std::isdigit(static_cast<unsigned char>(stem[0])) || stem[0] == 'v' || stem[0] == 'V')) {
        if (stem[0] != 'v' && stem[0] != 'V') return "v" + stem;
        return stem;
    }
    return "";
}

/** @brief Parse cucholix description.txt header line & Notes author credit */
struct ParsedCucholixDesc {
    std::string gameVersion;
    std::string categoryName;
    std::string author;
};

ParsedCucholixDesc parseCucholixDescription(const std::string& text) {
    ParsedCucholixDesc out;
    if (text.empty()) return out;

    // First non-empty line format: "Game Name | IPS | romfs | v1.0.1"
    size_t pos = 0;
    std::string firstLine;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = trimCopy(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        if (!line.empty()) {
            firstLine = line;
            break;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    if (!firstLine.empty() && firstLine.find('|') != std::string::npos) {
        bool hasIps = false;
        bool hasRomfs = false;
        size_t segStart = 0;
        int segIdx = 0;
        while (segStart <= firstLine.size()) {
            size_t bar = firstLine.find('|', segStart);
            std::string seg = trimCopy(bar == std::string::npos
                ? firstLine.substr(segStart)
                : firstLine.substr(segStart, bar - segStart));
            if (segIdx > 0 && !seg.empty()) {
                std::string low = toLowerCopy(seg);
                if (low.find("ips") != std::string::npos) hasIps = true;
                else if (low.find("romfs") != std::string::npos) hasRomfs = true;
                else if ((low[0] == 'v' && low.size() > 1 && std::isdigit(static_cast<unsigned char>(low[1]))) ||
                         std::isdigit(static_cast<unsigned char>(low[0]))) {
                    out.gameVersion = (seg[0] == 'v' || seg[0] == 'V') ? seg : ("v" + seg);
                }
            }
            if (bar == std::string::npos) break;
            segStart = bar + 1;
            segIdx++;
        }
        if (hasIps && hasRomfs) out.categoryName = "IPS + RomFS";
        else if (hasIps) out.categoryName = "IPS Graphics";
        else if (hasRomfs) out.categoryName = "RomFS Graphics";
    }

    // Detect well-known credited authors mentioned in Notes:
    std::string lowText = toLowerCopy(text);
    std::vector<std::string> authors;
    auto addAuthorIfMentioned = [&](const char* needle, const char* display) {
        if (lowText.find(needle) != std::string::npos) authors.emplace_back(display);
    };
    addAuthorIfMentioned("eclipse00074", "ECLIPSE00074");
    addAuthorIfMentioned("masagrator", "MasaGratoR");
    addAuthorIfMentioned("theboy181", "theboy181");
    addAuthorIfMentioned("keatonthebot", "KeatonTheBot");
    addAuthorIfMentioned("ketaonthebot", "KeatonTheBot");
    addAuthorIfMentioned("fl4sh", "Fl4sh_");
    addAuthorIfMentioned("stevensnd", "StevensND");
    addAuthorIfMentioned("hazerou", "Hazerou");
    addAuthorIfMentioned("cucholix", "cucholix");

    if (!authors.empty()) {
        for (size_t i = 0; i < authors.size(); ++i) {
            if (i > 0) out.author += " / ";
            out.author += authors[i];
        }
    }
    return out;
}

/** @brief Classify a patch name into local modType + display category */
void classifyPatch(const std::string& modName, std::string& outType, std::string& outCategory) {
    std::string low = toLowerCopy(modName);
    static const char* kRatios[] = {"21'9", "21.9", "21-9", "21`9", "219", "32'9", "32.9", "16'10", "16.10", "ultrawide", "aspect"};
    bool aspect = std::any_of(std::begin(kRatios), std::end(kRatios), [&](const char* r) { return low.find(r) != std::string::npos; });
    if (low.find("fps") != std::string::npos) {
        outType = "performance";
        outCategory = "FPS Patch";
    } else if (aspect) {
        outType = "graphics";
        outCategory = "Aspect / Ultrawide";
    } else if (low.find("1080") != std::string::npos || low.find("4k") != std::string::npos ||
               low.find("2k") != std::string::npos || low.find("5k") != std::string::npos ||
               low.find("8k") != std::string::npos || low.find("1440") != std::string::npos ||
               low.find("1620") != std::string::npos || low.find("2160") != std::string::npos ||
               low.find("1800") != std::string::npos || low.find("900p") != std::string::npos ||
               low.find("720p") != std::string::npos || low.find("resolution") != std::string::npos ||
               low.find("scaling") != std::string::npos || low.find("quality") != std::string::npos) {
        outType = "graphics";
        outCategory = "Resolution";
    } else if (low.find("fxaa") != std::string::npos || low.find("bloom") != std::string::npos ||
               low.find("dof") != std::string::npos || low.find("lod") != std::string::npos ||
               low.find("grain") != std::string::npos || low.find("blur") != std::string::npos ||
               low.find("filter") != std::string::npos || low.find("shadow") != std::string::npos) {
        outType = "graphics";
        outCategory = "Visual Tweaks";
    } else {
        outType = "other";
        outCategory = "Switch Patch";
    }
}

/** @brief theboy181 layout: <GameName>/[<TID>]/<Version>/<FileName> */
PatchRepoPath parseTheBoy181Path(const std::string& relPath) {
    PatchRepoPath p;
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos <= relPath.size()) {
        size_t sl = relPath.find('/', pos);
        if (sl == std::string::npos) {
            segs.push_back(relPath.substr(pos));
            break;
        }
        segs.push_back(relPath.substr(pos, sl - pos));
        pos = sl + 1;
    }
    if (segs.size() < 4) return p;

    p.tid = stripTidBrackets(segs[1]);
    const std::string& fileName = segs.back();
    if (!isValidHexTid16(p.tid) || fileName.empty() || fileName == "...") return p;
    if (!endsWithIgnoreCase(fileName, ".pchtxt") && !endsWithIgnoreCase(fileName, ".rar") &&
        !endsWithIgnoreCase(fileName, ".zip") && !endsWithIgnoreCase(fileName, ".7z")) return p;

    p.gameName = segs[0];
    p.gameVersion = segs[2];
    p.modName = fileName.substr(0, fileName.rfind('.'));
    p.valid = true;
    return p;
}

struct DownloadFileWriter {
    std::FILE* fp = nullptr;
    size_t written = 0;
    bool writeError = false;
    ~DownloadFileWriter() {
        if (fp) std::fclose(fp);
    }
};

} // namespace

GitHubSwitchModsProvider::GitHubSwitchModsProvider(StoreProviderId providerId)
    : m_providerId(providerId) {
}

std::string GitHubSwitchModsProvider::providerKey() const {
    return sourceInfo(m_providerId).key;
}

std::string GitHubSwitchModsProvider::displayName() const {
    return brls::getStr(sourceInfo(m_providerId).nameKey);
}

bool GitHubSwitchModsProvider::supportsCategories() const {
    return m_providerId != StoreProviderId::CucholixMods;
}

std::string GitHubSwitchModsProvider::repoSlug() const {
    return sourceInfo(m_providerId).repo;
}

std::string GitHubSwitchModsProvider::repoBranch() const {
    return sourceInfo(m_providerId).branch;
}

std::string GitHubSwitchModsProvider::treeCachePath() const {
    return std::string(config::modShopDir) + sourceInfo(m_providerId).cacheName + ".json";
}

std::string GitHubSwitchModsProvider::etagCachePath() const {
    return std::string(config::modShopDir) + sourceInfo(m_providerId).cacheName + ".etag";
}

void GitHubSwitchModsProvider::refreshCatalog() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_forceIndexRefresh = true;
    m_cucholixRemoteChecked = false;
    m_descCache.clear();
    appLog::info("GitHubMods", "Marked " + providerKey() + " for catalog refresh");
}

bool GitHubSwitchModsProvider::parseCucholixTidJsonLocked(const char* data, size_t size) {
    if (!data || size == 0) return false;
    yyjson_doc* doc = yyjson_read(data, size, 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* games = root ? yyjson_obj_get(root, "games") : nullptr;
    size_t added = 0;
    if (games && yyjson_is_obj(games)) {
        yyjson_val* key = nullptr;
        yyjson_val* val = nullptr;
        size_t idx = 0, max = 0;
        yyjson_obj_foreach(games, idx, max, key, val) {
            const char* k = yyjson_get_str(key);
            const char* v = yyjson_get_str(val);
            if (k && *k && v && isValidHexTid16(v)) {
                m_cucholixTidMap[k] = toUpperCopy(v);
                added++;
            }
        }
    }
    yyjson_doc_free(doc);
    return added > 0;
}

void GitHubSwitchModsProvider::loadCucholixTidMapLocked() {
    if (m_cucholixMapLoaded) return;
    m_cucholixMapLoaded = true;

    // 1. Load bundled RomFS cucholix_tids.json baseline
    std::FILE* fp = std::fopen("romfs:/data/cucholix_tids.json", "rb");
    if (fp) {
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            long len = std::ftell(fp);
            if (len > 0 && len <= 512 * 1024 && std::fseek(fp, 0, SEEK_SET) == 0) {
                std::vector<char> buf(static_cast<size_t>(len));
                size_t got = std::fread(buf.data(), 1, buf.size(), fp);
                if (got > 0) parseCucholixTidJsonLocked(buf.data(), got);
            }
        }
        std::fclose(fp);
    }

    // 2. Overlay SD-cached remote cucholix_tids.json if present
    auto sdBytes = fs::readFile(config::cucholixTidsCachePath);
    if (!sdBytes.empty()) {
        parseCucholixTidJsonLocked(reinterpret_cast<const char*>(sdBytes.data()), sdBytes.size());
    }
}

void GitHubSwitchModsProvider::syncRemoteCucholixTidMap(std::stop_token token, bool forceRefresh) {
    if (m_providerId != StoreProviderId::CucholixMods || token.stop_requested()) return;

    auto now = std::chrono::steady_clock::now();
    bool shouldSync = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        loadCucholixTidMapLocked();
        if (forceRefresh || !m_cucholixRemoteChecked || (now - m_lastCucholixRemoteCheck) >= TREE_REFRESH_INTERVAL) {
            shouldSync = true;
            m_cucholixRemoteChecked = true;
            m_lastCucholixRemoteCheck = now;
        }
    }
    if (!shouldSync) return;

    http::Request req;
    req.method = http::Method::Get;
    req.url = config::cucholixTidsUrl;
    req.token = token;
    if (!forceRefresh && fs::fileExists(config::cucholixTidsCachePath)) {
        auto etagBytes = fs::readFile(config::cucholixTidsEtagPath);
        if (!etagBytes.empty()) {
            std::string etag = trimCopy(std::string(reinterpret_cast<const char*>(etagBytes.data()), etagBytes.size()));
            if (!etag.empty()) req.headers.push_back({"If-None-Match", etag});
        }
    }

    auto resp = http::requestToMemory(req);
    if (token.stop_requested() || resp.cancelled) return;
    if (resp.statusCode == 304) {
        appLog::info("GitHubMods", "Remote cucholix_tids.json up to date (HTTP 304)");
        return;
    }
    if (!api::utils::isOk(resp) || resp.body.empty()) return;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (parseCucholixTidJsonLocked(reinterpret_cast<const char*>(resp.body.data()), resp.body.size())) {
        fs::ensureDir(config::modShopDir);
        fs::writeFile(config::cucholixTidsCachePath, resp.body.data(), resp.body.size());
        std::string newEtag = trimCopy(getResponseHeader(resp, "etag"));
        if (!newEtag.empty()) {
            fs::writeFile(config::cucholixTidsEtagPath, newEtag.data(), newEtag.size());
        }
        appLog::info("GitHubMods", "Updated cucholix_tids.json (" + std::to_string(m_cucholixTidMap.size()) + " entries)");
    }
}

bool GitHubSwitchModsProvider::needsInstalledTidsLocked(const std::vector<uint64_t>& installedTids) const {
    // Cucholix folders are matched against the installed titles. The update check and the mod detail page can load the
    // index before the game list provides them, so the first real list has to rebuild it.
    return m_providerId == StoreProviderId::CucholixMods && !installedTids.empty() && m_lastInstalledTids.empty();
}

bool GitHubSwitchModsProvider::ensureIndexLoaded(
    const std::vector<uint64_t>& installedTids,
    std::stop_token token,
    std::string& outError) {

    // Fast path: index already loaded and fresh (no network mutex contention)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto now = std::chrono::steady_clock::now();
        if (m_indexLoaded && !m_forceIndexRefresh && !needsInstalledTidsLocked(installedTids) && (now - m_lastIndexCheck) < TREE_REFRESH_INTERVAL) {
            return true;
        }
    }

    if (token.stop_requested()) return false;

    // Single-flight lock: prevents concurrent fetchCategories() + fetchModList()
    // from firing duplicate GitHub API requests and racing on SD cache writes
    std::lock_guard<std::mutex> fetchLock(m_fetchMutex);
    if (token.stop_requested()) return false;

    auto now = std::chrono::steady_clock::now();
    bool alreadyLoaded = false;
    bool forceRefresh = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        alreadyLoaded = m_indexLoaded && !needsInstalledTidsLocked(installedTids);
        forceRefresh = m_forceIndexRefresh;
        if (m_indexLoaded && !m_forceIndexRefresh && !needsInstalledTidsLocked(installedTids) && (now - m_lastIndexCheck) < TREE_REFRESH_INTERVAL) {
            return true;
        }
    }

    TidMapCache::instance().ensureLoaded(token);
    if (token.stop_requested()) return false;

    if (m_providerId == StoreProviderId::CucholixMods) {
        syncRemoteCucholixTidMap(token, forceRefresh);
        if (token.stop_requested()) return false;
    }

    // Load cached ETag and SD JSON fallback if available
    std::string cachedEtag;
    auto etagBytes = fs::readFile(etagCachePath());
    if (!etagBytes.empty()) {
        cachedEtag = trimCopy(std::string(reinterpret_cast<const char*>(etagBytes.data()), etagBytes.size()));
    }
    auto cachedTreeBytes = fs::readFile(treeCachePath());

    // Fetch GitHub recursive tree (304 Not Modified costs 0 rate-limit quota)
    std::string url = "https://api.github.com/repos/" + repoSlug() + "/git/trees/" + repoBranch() + "?recursive=1";
    http::Request req;
    req.method = http::Method::Get;
    req.url = url;
    req.token = token;
    req.headers = {{"Accept", "application/vnd.github+json"}};
    if (!cachedEtag.empty() && !cachedTreeBytes.empty()) {
        req.headers.push_back({"If-None-Match", cachedEtag});
    }

    std::string body;
    std::string newEtag;
    bool overflow = false;
    auto resp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
        if (body.size() + size > MAX_TREE_JSON_BYTES) {
            overflow = true;
            return false;
        }
        body.append(reinterpret_cast<const char*>(data), size);
        return true;
    });

    if (token.stop_requested() || resp.cancelled) return false;

    const char* jsonPtr = nullptr;
    size_t jsonLen = 0;
    bool needsReparse = true;

    if (!overflow && api::utils::isOk(resp) && !body.empty()) {
        jsonPtr = body.data();
        jsonLen = body.size();
        newEtag = trimCopy(getResponseHeader(resp, "etag"));
        appLog::info("GitHubMods", "Fetched fresh tree for " + repoSlug() + " (" + std::to_string(body.size()) + " bytes)");
    } else if (resp.statusCode == 304 && !cachedTreeBytes.empty()) {
        appLog::info("GitHubMods", "Tree for " + repoSlug() + " up to date (HTTP 304)");
        if (alreadyLoaded && !forceRefresh) {
            needsReparse = false;
        } else {
            jsonPtr = reinterpret_cast<const char*>(cachedTreeBytes.data());
            jsonLen = cachedTreeBytes.size();
        }
    } else if (!cachedTreeBytes.empty()) {
        appLog::warn("GitHubMods", "Using SD cache fallback for " + repoSlug() + " (HTTP " + std::to_string(resp.statusCode) + ")");
        if (alreadyLoaded && !forceRefresh) {
            needsReparse = false;
        } else {
            jsonPtr = reinterpret_cast<const char*>(cachedTreeBytes.data());
            jsonLen = cachedTreeBytes.size();
        }
    } else {
        outError = api::utils::responseErrorMessage(resp);
        appLog::error("GitHubMods", "Tree load failed for " + repoSlug() + ": " + outError);
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (needsReparse) {
        // The mod list and detail pages do not know the installed titles: reuse the ones the game list gave us
        if (!installedTids.empty()) m_lastInstalledTids = installedTids;
        if (!parseTreeLocked(jsonPtr, jsonLen, m_lastInstalledTids)) {
            // A damaged cache with a valid ETag would answer "304 not modified" forever: start clean next time
            fs::deleteFile(etagCachePath());
            fs::deleteFile(treeCachePath());
            outError = api::utils::getParseErrorMessage();
            appLog::error("GitHubMods", "Tree parse failed for " + repoSlug());
            return false;
        }
        m_indexLoaded = true;
        if (!body.empty() && jsonPtr == body.data()) {
            // Save the ETag only when the tree it describes is safely on the card
            fs::deleteFile(etagCachePath());
            fs::ensureDir(config::modShopDir);
            if (fs::writeFile(treeCachePath(), body.data(), body.size()) == 0) {
                if (!newEtag.empty()) fs::writeFile(etagCachePath(), newEtag.data(), newEtag.size());
            } else {
                fs::deleteFile(treeCachePath());
            }
        }
    }
    m_forceIndexRefresh = false;
    m_lastIndexCheck = std::chrono::steady_clock::now();
    return true;
}

bool GitHubSwitchModsProvider::parseTreeLocked(
    const char* jsonData,
    size_t jsonSize,
    const std::vector<uint64_t>& installedTids) {

    if (m_providerId == StoreProviderId::CucholixMods) {
        return parseCucholixTreeLocked(jsonData, jsonSize, installedTids);
    }
    return parsePatchTreeLocked(jsonData, jsonSize);
}

bool GitHubSwitchModsProvider::parseCucholixTreeLocked(
    const char* jsonData,
    size_t jsonSize,
    const std::vector<uint64_t>& installedTids) {

    loadCucholixTidMapLocked();

    yyjson_doc* doc = yyjson_read(jsonData, jsonSize, 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* tree = root ? yyjson_obj_get(root, "tree") : nullptr;
    if (!tree || !yyjson_is_arr(tree)) {
        yyjson_doc_free(doc);
        return false;
    }

    // Build fallback normalized title -> TID map from local installed Switch titles & tid_map.json
    std::unordered_map<std::string, std::string> dynamicTitleToTid;
    for (uint64_t appId : installedTids) {
        std::string tid = toUpperCopy(format::appIdHex(appId));
        if (!isValidHexTid16(tid)) continue;
        auto meta = gameNacp::getGameNACP(appId);
        std::string nameEn = gameNacp::getEnglishName(appId);
        if (!meta.name.empty()) {
            std::string nk = normalizeTitleKey(meta.name);
            if (!nk.empty()) dynamicTitleToTid[nk] = tid;
        }
        if (!nameEn.empty()) {
            std::string nk = normalizeTitleKey(nameEn);
            if (!nk.empty()) dynamicTitleToTid[nk] = tid;
        }
    }
    for (const auto& e : TidMapCache::instance().allEntries()) {
        std::string nk = normalizeTitleKey(e.name);
        if (!nk.empty() && dynamicTitleToTid.find(nk) == dynamicTitleToTid.end()) {
            dynamicTitleToTid[nk] = toUpperCopy(e.tid);
        }
    }

    struct RawBlob {
        std::string path;
        std::string fileName;
        int64_t size = 0;
        std::string sha;
    };
    std::map<std::string, std::vector<RawBlob>> byFolder;

    size_t idx = 0, max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(tree, idx, max, item) {
        if (!yyjson_is_obj(item)) continue;
        yyjson_val* typeVal = yyjson_obj_get(item, "type");
        const char* typeStr = typeVal ? yyjson_get_str(typeVal) : nullptr;
        if (!typeStr || std::string(typeStr) != "blob") continue;

        yyjson_val* pathVal = yyjson_obj_get(item, "path");
        const char* pathStr = pathVal ? yyjson_get_str(pathVal) : nullptr;
        if (!pathStr || !*pathStr) continue;

        std::string relPath(pathStr);
        size_t s1 = relPath.find('/');
        if (s1 == std::string::npos) continue;
        std::string topDir = relPath.substr(0, s1);
        bool validTop = (topDir == "0-9") || (topDir.size() == 1 && topDir[0] >= 'A' && topDir[0] <= 'Z');
        if (!validTop) continue;

        size_t s2 = relPath.find('/', s1 + 1);
        if (s2 == std::string::npos || s2 + 1 >= relPath.size()) continue;
        std::string folderKey = relPath.substr(0, s2);
        std::string fileName = relPath.substr(relPath.rfind('/') + 1);

        yyjson_val* sizeVal = yyjson_obj_get(item, "size");
        int64_t fSize = 0;
        if (sizeVal && yyjson_is_uint(sizeVal)) fSize = static_cast<int64_t>(yyjson_get_uint(sizeVal));
        else if (sizeVal && yyjson_is_int(sizeVal)) fSize = yyjson_get_sint(sizeVal);

        yyjson_val* shaVal = yyjson_obj_get(item, "sha");
        const char* shaStr = shaVal ? yyjson_get_str(shaVal) : nullptr;

        byFolder[folderKey].push_back({std::move(relPath), std::move(fileName), fSize, shaStr ? std::string(shaStr) : ""});
    }
    yyjson_doc_free(doc);

    m_games.clear();
    m_modsByTid.clear();
    m_modByExtId.clear();

    std::unordered_map<std::string, size_t> gameIndexByTid;
    const std::string repo = repoSlug();
    const std::string branch = repoBranch();

    for (const auto& [folderKey, blobs] : byFolder) {
        std::string gameName = folderKey.substr(folderKey.find('/') + 1);
        std::string descPath;

        std::vector<RawBlob> singleArchives;
        std::map<std::string, std::vector<std::pair<int, RawBlob>>> multiParts;
        std::vector<RawBlob> pchtxtFiles;
        std::vector<RawBlob> ipsFiles;

        for (const auto& b : blobs) {
            std::string lowName = toLowerCopy(b.fileName);
            if (lowName == "description.txt") {
                descPath = b.path;
                continue;
            }
            if (startsWithIgnoreCase(lowName, "ue_ini")) continue;

            std::string mpStem;
            int partNum = parseRarPartNumber(b.fileName, mpStem);
            if (partNum > 0) {
                multiParts[mpStem].push_back({partNum, b});
            } else if (endsWithIgnoreCase(lowName, ".rar") ||
                       endsWithIgnoreCase(lowName, ".zip") ||
                       endsWithIgnoreCase(lowName, ".7z")) {
                singleArchives.push_back(b);
            } else if (endsWithIgnoreCase(lowName, ".pchtxt")) {
                pchtxtFiles.push_back(b);
            } else if (endsWithIgnoreCase(lowName, ".ips")) {
                ipsFiles.push_back(b);
            }
        }

        // Resolve Switch Base TID: static map -> dynamic NACP/tid_map title match -> fallback key
        std::string tid;
        auto mapIt = m_cucholixTidMap.find(folderKey);
        if (mapIt != m_cucholixTidMap.end()) {
            tid = mapIt->second;
        } else {
            std::string nk = normalizeTitleKey(gameName);
            auto dynIt = dynamicTitleToTid.find(nk);
            if (dynIt != dynamicTitleToTid.end()) {
                tid = dynIt->second;
            } else {
                std::string compact = compactAlnum(nk);
                for (const auto& [k, v] : dynamicTitleToTid) {
                    if (compactAlnum(k) == compact) {
                        tid = v;
                        break;
                    }
                }
            }
        }
        if (tid.empty()) {
            // Deterministic pseudo-TID fallback for future unmapped titles (still installable via archive's internal TID)
            char buf[20];
            std::snprintf(buf, sizeof(buf), "0100C000%08X", fnv1a32(folderKey));
            tid = buf;
        }

        // Build ordered downloadable file list: single archives -> multi-part archives -> raw .pchtxt -> raw .ips
        std::vector<api::mod::StoreFileInfo> files;
        std::string detectedVer;
        std::string fpAcc;

        auto sortByNameDesc = [](const RawBlob& a, const RawBlob& b) { return a.fileName > b.fileName; };
        std::sort(singleArchives.begin(), singleArchives.end(), sortByNameDesc);
        std::sort(pchtxtFiles.begin(), pchtxtFiles.end(), sortByNameDesc);

        for (const auto& b : singleArchives) {
            api::mod::StoreFileInfo fi;
            fi.fileId = b.path;
            fi.fileName = b.fileName;
            fi.downloadUrl = rawGithubUrl(repo, branch, b.path);
            fi.gameTidHint = tid;
            fi.fileSize = b.size;
            fi.checksum = b.sha.size() >= 8 ? b.sha.substr(0, 8) : b.sha;
            fi.description = "Switch IPS / RomFS Graphics Pack (cucholix)";
            fi.structureChecked = true;
            fi.compatibility = api::mod::StoreFileCompat::Compatible;
            fi.hasRomfs = true;
            fi.hasExefsPatches = true;
            fi.compatibilitySummary = "Switch IPS / RomFS";
            if (detectedVer.empty()) detectedVer = extractVersionFromFileName(b.fileName);
            fpAcc += b.sha;
            files.push_back(std::move(fi));
        }

        for (auto& [stem, parts] : multiParts) {
            std::sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            if (parts.empty()) continue;

            int64_t totalSz = 0;
            std::vector<std::string> partUrls;
            partUrls.reserve(parts.size());
            for (const auto& [pnum, rb] : parts) {
                totalSz += rb.size;
                partUrls.push_back(rawGithubUrl(repo, branch, rb.path));
                fpAcc += rb.sha;
            }

            api::mod::StoreFileInfo fi;
            fi.fileId = parts.front().second.path;
            fi.fileName = stem + ".rar (" + std::to_string(parts.size()) + " parts)";
            fi.downloadUrl = partUrls.front();
            fi.multiPartUrls = std::move(partUrls);
            fi.gameTidHint = tid;
            fi.fileSize = totalSz;
            fi.checksum = parts.front().second.sha.size() >= 8 ? parts.front().second.sha.substr(0, 8) : "";
            fi.description = "Multi-part Switch Graphics Pack (" + std::to_string(parts.size()) + " parts)";
            fi.structureChecked = true;
            fi.compatibility = api::mod::StoreFileCompat::Compatible;
            fi.hasRomfs = true;
            fi.hasExefsPatches = true;
            fi.compatibilitySummary = "Switch Multi-Part RAR";
            if (detectedVer.empty()) detectedVer = extractVersionFromFileName(parts.front().second.fileName);
            files.push_back(std::move(fi));
        }

        for (const auto& b : pchtxtFiles) {
            api::mod::StoreFileInfo fi;
            fi.fileId = b.path;
            fi.fileName = b.fileName;
            fi.downloadUrl = rawGithubUrl(repo, branch, b.path);
            fi.gameTidHint = tid;
            fi.fileSize = b.size;
            fi.checksum = b.sha.size() >= 8 ? b.sha.substr(0, 8) : b.sha;
            fi.isRawPchtxt = true;
            fi.description = "IPS Patch Source (.pchtxt, auto-converted on install)";
            fi.structureChecked = true;
            fi.compatibility = api::mod::StoreFileCompat::Compatible;
            fi.hasPchtxt = true;
            fi.compatibilitySummary = "Switch pchtxt -> IPS";
            if (detectedVer.empty()) detectedVer = extractVersionFromFileName(b.fileName);
            fpAcc += b.sha;
            files.push_back(std::move(fi));
        }

        for (const auto& b : ipsFiles) {
            api::mod::StoreFileInfo fi;
            fi.fileId = b.path;
            fi.fileName = b.fileName;
            fi.downloadUrl = rawGithubUrl(repo, branch, b.path);
            fi.gameTidHint = tid;
            fi.fileSize = b.size;
            fi.checksum = b.sha.size() >= 8 ? b.sha.substr(0, 8) : b.sha;
            fi.isRawIps = true;
            fi.description = "Switch IPS Patch (.ips)";
            fi.structureChecked = true;
            fi.compatibility = api::mod::StoreFileCompat::Compatible;
            fi.hasExefsPatches = true;
            fi.compatibilitySummary = "Switch IPS Patch";
            fpAcc += b.sha;
            files.push_back(std::move(fi));
        }

        if (files.empty()) continue;

        RepoModEntry mod;
        mod.externalId = "cucholix|" + folderKey;
        mod.modId = stableModId(mod.externalId);
        mod.gameTid = tid;
        mod.gameName = gameName;
        mod.folderPath = folderKey;
        mod.descriptionPath = descPath;
        mod.modName = gameName + " - Graphics Mod";
        mod.modType = "graphics";
        mod.categoryId = "graphics";
        mod.categoryName = (!singleArchives.empty() || !multiParts.empty())
            ? (!pchtxtFiles.empty() ? "IPS + RomFS" : "Switch Graphics")
            : "IPS Patch (.pchtxt)";
        mod.gameVersion = detectedVer.empty() ? "Switch" : detectedVer;
        mod.author = "cucholix & Community";
        mod.authorLink = config::cucholixGithubUrl;
        mod.profileUrl = githubTreeWebUrl(repo, branch, folderKey);
        mod.fingerprint = hexHash8(fpAcc);
        mod.primarySize = files.front().fileSize;
        mod.files = std::move(files);

        m_modByExtId[mod.externalId] = mod;
        m_modsByTid[tid].push_back(std::move(mod));

        auto git = gameIndexByTid.find(tid);
        if (git == gameIndexByTid.end()) {
            RepoGameEntry ge;
            ge.tid = tid;
            ge.name = gameName;
            ge.normName = normalizeTitleKey(gameName);
            ge.modCount = 1;
            gameIndexByTid[tid] = m_games.size();
            m_games.push_back(std::move(ge));
        } else {
            m_games[git->second].modCount++;
        }
    }

    return !m_games.empty();
}

bool GitHubSwitchModsProvider::parsePatchTreeLocked(const char* jsonData, size_t jsonSize) {
    yyjson_doc* doc = yyjson_read(jsonData, jsonSize, 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* tree = root ? yyjson_obj_get(root, "tree") : nullptr;
    if (!tree || !yyjson_is_arr(tree)) {
        yyjson_doc_free(doc);
        return false;
    }

    m_games.clear();
    m_modsByTid.clear();
    m_modByExtId.clear();

    std::unordered_map<std::string, size_t> gameIndexByTid;
    std::unordered_map<std::string, std::set<std::string>> versionsByTid;
    const SourceInfo& source = sourceInfo(m_providerId);
    const std::string repo = repoSlug();
    const std::string branch = repoBranch();

    size_t idx = 0, max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(tree, idx, max, item) {
        if (!yyjson_is_obj(item)) continue;
        yyjson_val* typeVal = yyjson_obj_get(item, "type");
        const char* typeStr = typeVal ? yyjson_get_str(typeVal) : nullptr;
        if (!typeStr || std::string(typeStr) != "blob") continue;

        yyjson_val* pathVal = yyjson_obj_get(item, "path");
        const char* pathStr = pathVal ? yyjson_get_str(pathVal) : nullptr;
        if (!pathStr || !*pathStr) continue;

        std::string relPath(pathStr);
        if (startsWithIgnoreCase(relPath, ".github/") || toLowerCopy(relPath) == "readme.md") continue;

        PatchRepoPath parsed = (m_providerId == StoreProviderId::TheBoy181Mods) ? parseTheBoy181Path(relPath) : parsePatchRepoPath(relPath);
        if (!parsed.valid) continue;

        yyjson_val* sizeVal = yyjson_obj_get(item, "size");
        int64_t fSize = 0;
        if (sizeVal && yyjson_is_uint(sizeVal)) fSize = static_cast<int64_t>(yyjson_get_uint(sizeVal));
        else if (sizeVal && yyjson_is_int(sizeVal)) fSize = yyjson_get_sint(sizeVal);
        if (fSize <= 2) continue;

        yyjson_val* shaVal = yyjson_obj_get(item, "sha");
        const char* shaStr = shaVal ? yyjson_get_str(shaVal) : nullptr;
        std::string sha = shaStr ? std::string(shaStr) : "";

        const std::string& tid = parsed.tid;
        const std::string& gameName = parsed.gameName;
        const std::string folder = relPath.substr(0, relPath.rfind('/'));
        const std::string fileName = relPath.substr(folder.size() + 1);

        std::string modType, catName;
        classifyPatch(parsed.modName, modType, catName);

        api::mod::StoreFileInfo fi;
        fi.fileId = relPath;
        fi.fileName = fileName;
        fi.downloadUrl = rawGithubUrl(repo, branch, relPath);
        fi.gameTidHint = tid;
        fi.fileSize = fSize;
        fi.checksum = sha.size() >= 8 ? sha.substr(0, 8) : sha;
        fi.isRawPchtxt = endsWithIgnoreCase(fileName, ".pchtxt");
        fi.isRawIps = endsWithIgnoreCase(fileName, ".ips");
        fi.description = std::string("Switch Patch") + (parsed.gameVersion.empty() ? "" : " (" + parsed.gameVersion + ")") + " by " + source.author;
        fi.structureChecked = true;
        fi.compatibility = api::mod::StoreFileCompat::Compatible;
        fi.hasPchtxt = fi.isRawPchtxt;
        fi.hasExefsPatches = fi.isRawIps || parsed.switchBuild;
        fi.compatibilitySummary = fi.isRawPchtxt ? "Switch pchtxt -> IPS" : (fi.hasExefsPatches ? "Switch IPS" : "Switch Patch");

        RepoModEntry mod;
        mod.externalId = std::string(source.idPrefix) + "|" + relPath;
        mod.modId = stableModId(mod.externalId);
        mod.gameTid = tid;
        mod.gameName = gameName;
        mod.folderPath = folder;
        mod.modName = parsed.modName + (parsed.switchBuild ? " [Switch]" : "");
        mod.modType = modType;
        mod.categoryId = parsed.gameVersion;
        mod.categoryName = catName;
        mod.gameVersion = format::cleanVersion(parsed.gameVersion);
        mod.author = source.author;
        mod.authorLink = source.url;
        mod.profileUrl = githubTreeWebUrl(repo, branch, folder);
        mod.fingerprint = sha.size() >= 8 ? sha.substr(0, 8) : hexHash8(relPath);
        mod.primarySize = fSize;
        mod.switchBuild = parsed.switchBuild;
        mod.files.push_back(std::move(fi));

        m_modByExtId[mod.externalId] = mod;
        m_modsByTid[tid].push_back(std::move(mod));
        if (!parsed.gameVersion.empty()) versionsByTid[tid].insert(parsed.gameVersion);

        auto git = gameIndexByTid.find(tid);
        if (git == gameIndexByTid.end()) {
            RepoGameEntry ge;
            ge.tid = tid;
            ge.name = gameName;
            ge.normName = normalizeTitleKey(gameName);
            ge.modCount = 1;
            gameIndexByTid[tid] = m_games.size();
            m_games.push_back(std::move(ge));
        } else {
            m_games[git->second].modCount++;
        }
    }
    yyjson_doc_free(doc);

    // Sort games alphabetically & versions descending (latest version first)
    for (auto& g : m_games) {
        auto vit = versionsByTid.find(g.tid);
        if (vit != versionsByTid.end()) {
            g.versions.assign(vit->second.begin(), vit->second.end());
            std::stable_sort(g.versions.begin(), g.versions.end(), [](const std::string& a, const std::string& b) { return compareVersions(a, b) > 0; });
        }
        auto mit = m_modsByTid.find(g.tid);
        if (mit != m_modsByTid.end()) {
            std::sort(mit->second.begin(), mit->second.end(), [](const RepoModEntry& a, const RepoModEntry& b) {
                int c = compareVersions(a.categoryId, b.categoryId);
                if (c != 0) return c > 0; // newest game version first
                if (a.modName != b.modName && a.switchBuild != b.switchBuild) return a.switchBuild;
                return a.modName < b.modName;
            });
        }
    }

    std::sort(m_games.begin(), m_games.end(), [](const RepoGameEntry& a, const RepoGameEntry& b) {
        return toLowerCopy(a.name) < toLowerCopy(b.name);
    });

    return !m_games.empty();
}

std::string GitHubSwitchModsProvider::fetchRawTextCached(const std::string& repoRelPath, std::stop_token token) {
    if (repoRelPath.empty()) return "";
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& item : m_descCache) {
            if (item.path == repoRelPath) return item.text;
        }
    }

    http::Request req;
    req.method = http::Method::Get;
    req.url = rawGithubUrl(repoSlug(), repoBranch(), repoRelPath);
    req.token = token;
    req.headers = {{"Accept", "text/plain"}};

    std::string text;
    bool overflow = false;
    auto resp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
        if (text.size() + size > MAX_DESC_TEXT_BYTES) {
            overflow = true;
            return false;
        }
        text.append(reinterpret_cast<const char*>(data), size);
        return true;
    });

    if (overflow || resp.cancelled || !api::utils::isOk(resp) || text.empty()) return "";

    // Normalize CRLF -> LF
    std::string clean;
    clean.reserve(text.size());
    for (char c : text) {
        if (c != '\r') clean.push_back(c);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_descCache.size() >= MAX_DESC_CACHE_ITEMS) {
            m_descCache.erase(m_descCache.begin());
        }
        m_descCache.push_back({repoRelPath, clean});
    }
    return clean;
}

std::string GitHubSwitchModsProvider::findMatchingGameTidLocked(
    const std::string& gameTid,
    const std::string& gameNameHint) const {

    std::string tidUpper = toUpperCopy(gameTid);
    if (!tidUpper.empty() && m_modsByTid.find(tidUpper) != m_modsByTid.end()) {
        return tidUpper;
    }

    // Fallback: match by normalized game title (covers EU/JP/Asia regional Title IDs)
    std::vector<std::string> candidateNames;
    if (!gameNameHint.empty()) candidateNames.push_back(gameNameHint);
    uint64_t appId = format::appIdFromHex(tidUpper);
    if (appId != 0) {
        std::string nameEn = gameNacp::getEnglishName(appId);
        if (!nameEn.empty()) candidateNames.push_back(nameEn);
    }
    if (auto mapped = TidMapCache::instance().findByTid(tidUpper)) {
        if (!mapped->name.empty()) candidateNames.push_back(mapped->name);
    }

    for (const auto& cand : candidateNames) {
        std::string nk = normalizeTitleKey(cand);
        if (nk.empty()) continue;
        std::string ck = compactAlnum(nk);
        for (const auto& g : m_games) {
            if (g.normName == nk || compactAlnum(g.normName) == ck) {
                return g.tid;
            }
        }
    }
    return "";
}

api::game::GameListResult GitHubSwitchModsProvider::fetchGameList(
    int page,
    int limit,
    const std::string& keyword,
    StoreGameFilter filter,
    const std::vector<uint64_t>& installedTids,
    std::stop_token token) {

    api::game::GameListResult result;
    if (token.stop_requested()) return result;

    std::string err;
    if (!ensureIndexLoaded(installedTids, token, err)) {
        result.error = err.empty() ? brls::getStr("other/api/networkError") : err;
        return result;
    }
    if (token.stop_requested()) return result;

    std::unordered_set<std::string> installedTidSet;
    std::unordered_map<std::string, std::string> installedNormNameToTid;
    for (uint64_t appId : installedTids) {
        std::string tid = toUpperCopy(format::appIdHex(appId));
        if (!isValidHexTid16(tid)) continue;
        installedTidSet.insert(tid);
        auto meta = gameNacp::getGameNACP(appId);
        std::string nameEn = gameNacp::getEnglishName(appId);
        if (!meta.name.empty()) installedNormNameToTid[normalizeTitleKey(meta.name)] = tid;
        if (!nameEn.empty()) installedNormNameToTid[normalizeTitleKey(nameEn)] = tid;
    }

    std::string kwNorm = normalizeTitleKey(keyword);
    std::string kwLower = toLowerCopy(keyword);
    std::vector<api::game::GameList> installedGames;
    std::vector<api::game::GameList> otherGames;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const char* sourceTag = sourceInfo(m_providerId).gameListTag;
        for (const auto& g : m_games) {
            bool isInstalled = installedTidSet.count(g.tid) > 0;
            std::string displayTid = g.tid;
            if (!isInstalled) {
                auto it = installedNormNameToTid.find(g.normName);
                if (it != installedNormNameToTid.end()) {
                    isInstalled = true;
                    displayTid = it->second; // Use user's actual regional TID so local NACP icon & install target match
                }
            }

            if (filter == StoreGameFilter::Installed && !isInstalled) continue;
            if (filter == StoreGameFilter::NotInstalled && isInstalled) continue;

            if (!keyword.empty()) {
                bool match = (!kwNorm.empty() && g.normName.find(kwNorm) != std::string::npos) ||
                             (toLowerCopy(g.name).find(kwLower) != std::string::npos) ||
                             (toLowerCopy(displayTid).find(kwLower) != std::string::npos);
                if (!match) continue;
            }

            api::game::GameList item;
            item.gameTid = displayTid;
            item.gameName = g.name;
            item.modCount = g.modCount;
            item.lastUpdate = sourceTag;
            item.installed = isInstalled;
            if (isInstalled) installedGames.push_back(std::move(item));
            else otherGames.push_back(std::move(item));
        }
    }

    std::vector<api::game::GameList> all;
    all.reserve(installedGames.size() + otherGames.size());
    for (auto& g : installedGames) all.push_back(std::move(g));
    for (auto& g : otherGames) all.push_back(std::move(g));

    result.total = static_cast<int>(all.size());
    int safePage = std::max(1, page);
    int safeLimit = std::max(1, limit);
    size_t start = static_cast<size_t>((safePage - 1) * safeLimit);
    if (start < all.size()) {
        size_t end = std::min(all.size(), start + static_cast<size_t>(safeLimit));
        result.list.assign(
            std::make_move_iterator(all.begin() + static_cast<ptrdiff_t>(start)),
            std::make_move_iterator(all.begin() + static_cast<ptrdiff_t>(end)));
    }

    result.success = true;
    return result;
}

api::game::NameResult GitHubSwitchModsProvider::fetchGameName(const std::string& tid, std::stop_token token) {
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

    std::string err;
    if (ensureIndexLoaded({}, token, err)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& g : m_games) {
            if (g.tid == tidUpper) {
                result.success = true;
                result.name = g.name;
                return result;
            }
        }
    }
    return result;
}

api::game::IconResult GitHubSwitchModsProvider::fetchGameIcon(
    const std::string&,
    const api::game::IconCacheValidator&,
    std::stop_token) {
    // StoreGameList automatically uses local Switch NACP icon for installed games or default icon
    return {};
}

StoreCategoryListResult GitHubSwitchModsProvider::fetchCategories(
    const std::string& gameTid,
    const std::string& gameNameHint,
    std::stop_token token) {

    StoreCategoryListResult result;
    if (!supportsCategories()) {
        result.success = true;
        return result;
    }

    std::string err;
    if (!ensureIndexLoaded({}, token, err)) {
        result.error = err;
        return result;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    std::string matchedTid = findMatchingGameTidLocked(gameTid, gameNameHint);
    if (!matchedTid.empty()) {
        for (const auto& g : m_games) {
            if (g.tid == matchedTid) {
                for (const auto& v : g.versions) {
                    result.categories.push_back({v, format::cleanVersion(v)});
                }
                break;
            }
        }
    }
    result.success = true;
    return result;
}

api::mod::ModListResult GitHubSwitchModsProvider::fetchModList(
    const StoreModQuery& query,
    std::stop_token token) {

    api::mod::ModListResult result;
    result.gameTid = toUpperCopy(query.gameTid);
    result.gameName = query.gameNameHint;
    if (token.stop_requested()) return result;

    std::string err;
    if (!ensureIndexLoaded({}, token, err)) {
        result.error = err.empty() ? brls::getStr("other/api/networkError") : err;
        return result;
    }
    if (token.stop_requested()) return result;

    std::vector<api::mod::ModList> allEntries;
    std::string kwLower = toLowerCopy(query.keyword);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string matchedTid = findMatchingGameTidLocked(query.gameTid, query.gameNameHint);
        auto it = matchedTid.empty() ? m_modsByTid.end() : m_modsByTid.find(matchedTid);
        if (it != m_modsByTid.end()) {
            for (const auto& m : it->second) {
                if (!query.categoryId.empty() && m.categoryId != query.categoryId) continue;
                if (!kwLower.empty()) {
                    bool match = (toLowerCopy(m.modName).find(kwLower) != std::string::npos) ||
                                 (toLowerCopy(m.author).find(kwLower) != std::string::npos) ||
                                 (toLowerCopy(m.gameVersion).find(kwLower) != std::string::npos) ||
                                 (toLowerCopy(m.categoryName).find(kwLower) != std::string::npos);
                    if (!match) continue;
                }

                api::mod::ModList item;
                item.modId = m.modId;
                item.externalId = m.externalId;
                item.providerKey = providerKey();
                item.modName = m.modName;
                item.modType = m.modType;
                item.categoryName = m.categoryName;
                item.modVersion = m.files.size() > 1 ? (std::to_string(m.files.size()) + " files") : "Switch";
                item.gameVersion = m.gameVersion;
                item.author = m.author;
                item.authorLink = m.authorLink;
                item.fileCrc32 = m.fingerprint;
                allEntries.push_back(std::move(item));
            }
        }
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

    result.hasExplicitMore = true;
    result.hasMore = (start + result.list.size()) < allEntries.size();
    result.success = true;
    return result;
}

api::mod::ModDetailResult GitHubSwitchModsProvider::fetchModDetail(
    const StoreModDetailRequest& request,
    std::stop_token token) {

    api::mod::ModDetailResult result;
    if (token.stop_requested()) return result;

    std::string err;
    if (!ensureIndexLoaded({}, token, err)) {
        result.error = err.empty() ? brls::getStr("other/api/networkError") : err;
        return result;
    }

    RepoModEntry found;
    bool hasFound = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_modByExtId.find(request.externalId);
        if (it != m_modByExtId.end()) {
            found = it->second;
            hasFound = true;
        } else if (request.modId > 0) {
            for (const auto& [k, v] : m_modByExtId) {
                if (v.modId == request.modId) {
                    found = v;
                    hasFound = true;
                    break;
                }
            }
        }
    }

    if (!hasFound) {
        result.error = brls::getStr("page/storeModDetail/loadFailed");
        return result;
    }

    api::mod::ModDetail& d = result.detail;
    d.modId = found.modId;
    d.externalId = found.externalId;
    d.providerKey = providerKey();
    d.gameTid = !request.gameTid.empty() ? toUpperCopy(request.gameTid) : found.gameTid;
    d.gameName = !request.gameNameHint.empty() ? request.gameNameHint : found.gameName;
    d.gameNameEn = found.gameName;
    d.modName = found.modName;
    d.modType = found.modType;
    d.categoryName = found.categoryName;
    d.modVersion = "Switch";
    d.gameVersion = found.gameVersion;
    d.author = found.author;
    d.authorLink = found.profileUrl.empty() ? found.authorLink : found.profileUrl;
    d.profileUrl = found.profileUrl;
    d.fileSize = found.primarySize;
    d.fileCrc32 = found.fingerprint;
    d.files = found.files;
    // Propagate user's actual regional TID into file hints
    for (auto& f : d.files) {
        if (!d.gameTid.empty()) f.gameTidHint = d.gameTid;
    }

    if (m_providerId == StoreProviderId::CucholixMods) {
        std::string rawDesc = fetchRawTextCached(found.descriptionPath, token);
        if (!rawDesc.empty()) {
            auto parsed = parseCucholixDescription(rawDesc);
            if (!parsed.gameVersion.empty()) d.gameVersion = parsed.gameVersion;
            if (!parsed.categoryName.empty()) d.categoryName = parsed.categoryName;
            if (!parsed.author.empty()) d.author = parsed.author;
            d.description = rawDesc;
            d.description += "\n\n---\nSource: cucholix/NX-IPS-romfs-compilation (MIT License)\n"
                             "Credits: cucholix, ECLIPSE00074, MasaGratoR, theboy181, Fl4sh_, StevensND, Hazerou, KeatonTheBot & contributors.\n"
                             "Note: Graphics mods are tuned for overclocked Switch hardware (Mariko/Erista) and require the exact game version listed above.";
        } else {
            d.description = found.gameName + " — Nintendo Switch Graphics / IPS / RomFS Mod.\n\n"
                            "Source: cucholix/NX-IPS-romfs-compilation (MIT License)\n"
                            "Credits: cucholix, ECLIPSE00074, MasaGratoR, theboy181, Fl4sh_, StevensND, Hazerou, KeatonTheBot & contributors.";
        }
    } else {
        d.description = found.gameName + " [" + d.gameTid + "]\n"
                        "Patch: " + found.modName + "\n"
                        "Compatible Game Version: " + (found.gameVersion.empty() ? std::string("not stated by the author") : found.gameVersion) + "\n"
                        "Category: " + found.categoryName + "\n\n"
                        ".pchtxt patches are automatically converted to Atmosphere IPS32 (/atmosphere/exefs_patches/) when installed via NX-Mod-Manager-Reborn.\n\n";
        if (found.switchBuild) d.description += brls::getStr("page/storeModDetail/patchForSwitch") + "\n\n";
        else if (m_providerId != StoreProviderId::TheBoy181Mods) d.description += brls::getStr("page/storeModDetail/patchEmulatorTested") + "\n\n";
        const SourceInfo& source = sourceInfo(m_providerId);
        d.description += std::string("---\nSource: ") + source.repo + "\n"
                         "Author & Credits: " + source.author + " (" + source.url + ")";
    }

    result.success = true;
    return result;
}

bool GitHubSwitchModsProvider::inspectFileStructure(api::mod::StoreFileInfo& file, std::stop_token) {
    file.structureChecked = true;
    if (file.compatibility == api::mod::StoreFileCompat::Unknown) {
        file.compatibility = api::mod::StoreFileCompat::Compatible;
    }
    return true;
}

api::mod::ScreenshotResult GitHubSwitchModsProvider::fetchScreenshot(const std::string&, std::stop_token) {
    return {};
}

api::ApiResult GitHubSwitchModsProvider::downloadModFile(
    const api::mod::StoreFileInfo& file,
    const std::string& destPath,
    DownloadProgressCallback progress,
    std::stop_token token) {

    api::ApiResult result;
    if (file.downloadUrl.empty()) {
        result.error = brls::getStr("other/api/networkError");
        return result;
    }

    auto slash = destPath.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        fs::ensureDir(destPath.substr(0, slash));
    }

    constexpr int kMaxAttempts = 3;
    http::Response lastResp;
    bool lastWriteError = false;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (token.stop_requested()) return result;

        DownloadFileWriter writer;
        writer.fp = std::fopen(destPath.c_str(), "wb");
        if (!writer.fp) {
            result.error = brls::getStr("other/installer/createFileFailed", "fopen");
            return result;
        }
        std::setvbuf(writer.fp, nullptr, _IOFBF, DOWNLOAD_IO_BUFFER_BYTES);

        http::Request req;
        req.method = http::Method::Get;
        req.url = file.downloadUrl;
        req.token = token;
        req.progress = progress;

        lastResp = http::requestStream(req, [&](const uint8_t* data, size_t size) -> bool {
            if (!writer.fp) return false;
            if (std::fwrite(data, 1, size, writer.fp) != size) {
                writer.writeError = true;
                return false;
            }
            writer.written += size;
            return true;
        });
        lastWriteError = writer.writeError;

        if (writer.fp) {
            if (std::fflush(writer.fp) != 0) lastWriteError = true;
            if (std::fclose(writer.fp) != 0) lastWriteError = true;
            writer.fp = nullptr;
        }

        if (token.stop_requested() || lastResp.cancelled) {
            fs::deleteFile(destPath);
            return result;
        }

        if (!lastWriteError && api::utils::isOk(lastResp) && writer.written > 0) {
            result.success = true;
            return result;
        }

        fs::deleteFile(destPath);

        if (lastWriteError) break;
        if (lastResp.statusCode >= 400 && lastResp.statusCode < 500 &&
            lastResp.statusCode != 408 && lastResp.statusCode != 429) {
            break;
        }
    }

    result.error = lastWriteError
        ? brls::getStr("other/api/saveFailed")
        : api::utils::responseErrorMessage(lastResp);
    return result;
}

api::mod::ModUpdateCheckResult GitHubSwitchModsProvider::checkModUpdates(
    const std::string&,
    const std::string& modsJson,
    std::stop_token token) {
    api::mod::ModUpdateCheckResult r;
    const auto installed = api::mod::parseUpdateCheckJson(modsJson);
    std::string err;
    if (!installed.empty() && !ensureIndexLoaded({}, token, err)) {
        r.error = err;
        return r;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& [extId, mod] : m_modByExtId) {
        auto it = installed.find(mod.modId);
        if (it != installed.end() && !mod.fingerprint.empty() && mod.fingerprint != it->second) r.updatedModIds.push_back(mod.modId);
    }
    r.success = true;
    return r;
}
