/**
 * GameBananaProvider - Clean-room GameBanana public API v11 implementation (GPL-2.0)
 *
 * Uses libcurl (http.hpp) + yyjson with zero C++ exceptions and strict RAM bounds
 * for Nintendo Switch Full-RAM and Applet Mode stability.
 */

#include "store/gameBananaProvider.hpp"
#include "api/utils.hpp"
#include "store/tidMap.hpp"
#include "utils/fsHelper.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include "utils/gameNacp.hpp"
#include "utils/http.hpp"
#include "utils/textClean.hpp"
#include "yyjson.h"

#include <algorithm>
#include <borealis/core/i18n.hpp>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <unordered_map>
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

/** @brief Remove trademark symbols, normalize curly quotes/dashes and extra spaces before GameBanana lookup */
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
        // Normalize UTF-8 curly single quotes (E2 80 98/99) -> ASCII '\''
        if (c == 0xE2 && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(raw[i + 2]) == 0x98 || static_cast<unsigned char>(raw[i + 2]) == 0x99)) {
            out.push_back('\'');
            i += 3;
            continue;
        }
        // Normalize UTF-8 en-dash / em-dash (E2 80 93/94) -> ASCII '-'
        if (c == 0xE2 && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(raw[i + 2]) == 0x93 || static_cast<unsigned char>(raw[i + 2]) == 0x94)) {
            out.push_back('-');
            i += 3;
            continue;
        }
        // Normalize UTF-8 ideographic fullwidth space (E3 80 80) -> ASCII ' '
        if (c == 0xE3 && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
            static_cast<unsigned char>(raw[i + 2]) == 0x80) {
            out.push_back(' ');
            i += 3;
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

/** @brief Strip Nintendo Switch platform/bundle suffixes that break GameBanana NameMatch */
std::string stripSwitchEditionSuffixes(const std::string& cleaned) {
    std::string low = toLowerCopy(cleaned);
    static const char* kCutMarkers[] = {
        " - nintendo switch 2 edition",
        " - nintendo switch edition",
        ": nintendo switch 2 edition",
        ": nintendo switch edition",
        " nintendo switch 2 edition",
        " nintendo switch edition",
        " for nintendo switch",
        " on nintendo switch",
        " (nintendo switch)",
        " (switch)",
        " + star-crossed world",
        " + aoc bundle",
        " + expansion pass",
        " + nintendo switch online",
        " + meetup in ",
        " + jamboree tv"
    };
    size_t bestCut = cleaned.size();
    for (const char* marker : kCutMarkers) {
        size_t pos = low.find(marker);
        if (pos != std::string::npos && pos < bestCut && pos >= 3) {
            bestCut = pos;
        }
    }
    std::string out = cleaned.substr(0, bestCut);
    while (!out.empty() && (out.back() == ' ' || out.back() == '-' || out.back() == ':' || out.back() == '+')) {
        out.pop_back();
    }
    return out;
}

/** @brief Strip secondary edition subtitles only as a last-resort GameBanana fallback */
std::string stripSecondaryEditionSuffix(const std::string& title) {
    std::string low = toLowerCopy(title);
    static const char* kSuffixes[] = {
        " - master collection version",
        ": royal edition",
        " - complete edition",
        ": complete edition",
        ": definitive edition",
        " definitive edition",
        " hd remaster"
    };
    size_t bestCut = title.size();
    for (const char* marker : kSuffixes) {
        size_t pos = low.find(marker);
        if (pos != std::string::npos && pos < bestCut && pos >= 3) {
            bestCut = pos;
        }
    }
    std::string out = title.substr(0, bestCut);
    while (!out.empty() && (out.back() == ' ' || out.back() == '-' || out.back() == ':')) {
        out.pop_back();
    }
    return out;
}

/** @brief Extract meaningful lowercase alphanumeric tokens (preserving sequel numbers, dropping platform noise) */
std::vector<std::string> extractCoreTokens(const std::string& raw) {
    std::string folded = foldForSearch(stripSwitchEditionSuffixes(cleanTitleForSearch(raw)));
    static const std::unordered_set<std::string> kStop = {
        "the", "of", "and", "a", "an", "for", "in", "on", "to", "by", "with",
        "nintendo", "switch", "edition", "version", "game", "bundle", "pack"
    };
    std::vector<std::string> tokens;
    std::unordered_set<std::string> seen;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty()) return;
        bool isDigits = std::all_of(cur.begin(), cur.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; });
        if ((isDigits || cur.size() >= 2) && kStop.count(cur) == 0 && seen.insert(cur).second) {
            tokens.push_back(cur);
        }
        cur.clear();
    };
    for (unsigned char ch : folded) {
        if (std::isalnum(ch)) cur.push_back(static_cast<char>(ch));
        else flush();
    }
    flush();
    return tokens;
}

/** @brief Verify two game titles refer to the same game (guards against stale/corrupt tid_map overrides) */
bool titlesLooselyMatch(const std::string& a, const std::string& b) {
    auto ta = extractCoreTokens(a);
    auto tb = extractCoreTokens(b);
    if (ta.empty() || tb.empty()) return true; // Cannot disprove without tokens
    std::unordered_set<std::string> setB(tb.begin(), tb.end());
    int overlap = 0;
    for (const auto& t : ta) {
        if (setB.count(t) > 0) overlap++;
    }
    return overlap > 0;
}

/** @brief Convert GameBanana HTML description to clean readable plain text */
void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

/** @brief Decode "&#39;", "&#x27;" and the common named entities; false when it is not a known entity */
bool decodeHtmlEntity(const std::string& ent, std::string& out) {
    if (ent.size() > 3 && ent[1] == '#') {
        bool hex = ent[2] == 'x' || ent[2] == 'X';
        const char* digits = ent.c_str() + (hex ? 3 : 2);
        char* end = nullptr;
        unsigned long cp = std::strtoul(digits, &end, hex ? 16 : 10);
        if (end == digits || *end != ';') return false;
        if (cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        appendUtf8(out, cp == 0xA0 ? 0x20 : static_cast<uint32_t>(cp));
        return true;
    }
    static const std::unordered_map<std::string, const char*> kNamed = {
        {"&amp;", "&"},      {"&lt;", "<"},       {"&gt;", ">"},       {"&quot;", "\""},    {"&apos;", "'"},
        {"&nbsp;", " "},     {"&ndash;", "–"},    {"&mdash;", "—"},    {"&hellip;", "…"},   {"&bull;", "•"},
        {"&middot;", "·"},   {"&lsquo;", "‘"},    {"&rsquo;", "’"},    {"&ldquo;", "“"},    {"&rdquo;", "”"},
        {"&laquo;", "«"},    {"&raquo;", "»"},    {"&copy;", "©"},     {"&reg;", "®"},      {"&trade;", "™"},
        {"&deg;", "°"},      {"&times;", "×"},    {"&rarr;", "→"},     {"&larr;", "←"},
    };
    auto it = kNamed.find(ent);
    if (it == kNamed.end()) return false;
    out += it->second;
    return true;
}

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
            if (semi != std::string::npos && semi - i <= 9 && decodeHtmlEntity(html.substr(i, semi - i + 1), out)) {
                i = semi + 1;
                continue;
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
    // "latest" = most recently created OR updated first (sorted by _tsDateModified).
    // Generic_Newest only sorts by upload date, so freshly updated older mods sank to the bottom.
    return "Generic_LatestModified";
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

bool isExplicitNonSwitchGameName(const std::string& rawName) {
    std::string low = toLowerCopy(rawName);
    if (low.find("switch") != std::string::npos) return false;
    static const char* kNonSwitch[] = {
        "(pc)", "(ps4)", "(ps5)", "(ps3)", "(ps2)", "(psp)", "(vita)",
        "(xbox)", "(wii u)", "(wiiu)", "(3ds)", "(wii)", "(gba)", "(ds)",
        "(nds)", "(gamecube)", "(gc)", "(n64)", "(snes)", "(nes)",
        "(mobile)", "(android)", "(ios)", "java edition", "wii u edition",
        "3ds edition"
    };
    for (const char* marker : kNonSwitch) {
        if (low.find(marker) != std::string::npos) return true;
    }
    return false;
}

bool endsWithLow(const std::string& low, const char* suffix) {
    size_t slen = std::strlen(suffix);
    return low.size() >= slen && low.compare(low.size() - slen, slen, suffix) == 0;
}

/** @brief Detect PC mod-manager differential packages (.bnp BCML / .tkcl TKMM) that cannot be extracted directly to Switch SD */
bool isPcModManagerArchiveFileName(const std::string& fileName) {
    std::string low = toLowerCopy(fileName);
    return endsWithLow(low, ".bnp") || endsWithLow(low, ".tkcl");
}

bool isKnownUnrealSwitchTid(const std::string& rawTid) {
    std::string up = rawTid;
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return up == "0100A250097F0000" || up == "010063B012DC6000" ||
           up == "0100B870126CE000" || up == "010069C01AB82000" ||
           up == "0100B7C00933A000" || up == "01006000040C2000" ||
           up == "01007A3009184000";
}

bool isSmashUltimateTid(const std::string& rawTid) {
    std::string up = rawTid;
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return up == "01006A800016E000";
}

bool isSwitchAssetExtLow(const std::string& lowPath) {
    auto dot = lowPath.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = lowPath.substr(dot);
    static const char* kExts[] = {
        ".szs", ".bars", ".bfres", ".bntx", ".byaml", ".byml", ".sarc", ".zs",
        ".bfstm", ".bfwav", ".bfsar", ".bfgrp", ".bwav", ".pack", ".bcsv",
        ".msbt", ".trpak", ".gfpak", ".cpk", ".bflyt", ".bflan", ".bflim",
        ".ptcl", ".bgenv", ".kcl", ".bdat", ".arc", ".awb", ".acb", ".bnsh",
        ".nus3audio", ".prc", ".lzs", ".usm", ".narc", ".sbfres", ".bgyml",
        ".ainb", ".asb", ".rstbl", ".zstd", ".nutexb", ".numdlb", ".numshb",
        ".trmbf", ".trmdl", ".trmsh", ".trmtr", ".trmmt", ".trskl", ".trpfd",
        ".trpfs", ".trpokecfg"
    };
    for (const char* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

bool isKnownBareRomfsSegment(const std::string& segLow) {
    static const char* kDirs[] = {
        "driver", "kart", "course", "audio", "ui", "racecommon", "mapobj",
        "actor", "model", "pack", "map", "event", "sound", "shader", "banc",
        "mals", "rsdb", "system", "layout", "effect", "stage", "objectdata",
        "stagedata", "localizeddata", "layoutdata", "sounddata", "systemdata",
        "bcsv", "message", "eventflow", "arc", "world", "pokemon",
        "ik_pokemon", "ik_chara", "avalon", "codex_shop", "chara_data",
        "streamingassets", "chr", "menu", "stream", "cpk", "chara", "battle"
    };
    for (const char* d : kDirs) {
        if (segLow == d) return true;
    }
    return false;
}

/** @brief Analyze flattened archive file paths from GameBanana Core API before download */
void analyzeFlattenedFileList(yyjson_val* rootVal, api::mod::StoreFileInfo& file) {
    if (!rootVal) return;

    std::vector<std::string> paths;
    std::vector<yyjson_val*> stack;
    stack.push_back(rootVal);
    constexpr int MAX_NODES = 6000;
    int visited = 0;

    while (!stack.empty() && visited < MAX_NODES) {
        yyjson_val* cur = stack.back();
        stack.pop_back();
        visited++;
        if (yyjson_is_str(cur)) {
            const char* s = yyjson_get_str(cur);
            if (s && *s) paths.emplace_back(s);
        } else if (yyjson_is_arr(cur)) {
            size_t idx, max;
            yyjson_val* item;
            yyjson_arr_foreach(cur, idx, max, item) {
                stack.push_back(item);
            }
        } else if (yyjson_is_obj(cur)) {
            size_t idx, max;
            yyjson_val* k;
            yyjson_val* v;
            yyjson_obj_foreach(cur, idx, max, k, v) {
                const char* ks = yyjson_get_str(k);
                if (ks && *ks) paths.emplace_back(ks);
                stack.push_back(v);
            }
        }
    }

    if (paths.empty()) {
        file.compatibility = api::mod::StoreFileCompat::Unknown;
        file.structureChecked = true;
        return;
    }

    bool hasExplicitUltimateMods = false;
    bool hasMenuSarc = false;
    bool hasLoosePngIcons = false;
    bool hasManifestYml = false;
    bool hasMetaYml = false;
    bool hasBcmlLogs = false;
    bool isSmash = isSmashUltimateTid(file.gameTidHint);
    bool isUnrealTid = isKnownUnrealSwitchTid(file.gameTidHint);

    if (isPcModManagerArchiveFileName(file.fileName)) {
        file.hasPcFiles = true;
        file.hasPcModManagerPkg = true;
    }

    for (const std::string& raw : paths) {
        std::string low = toLowerCopy(raw);
        for (char& c : low) if (c == '\\') c = '/';

        // Skip macOS metadata entries
        if (low.find("__macosx/") != std::string::npos || low.find("/.ds_store") != std::string::npos) continue;

        // Detect UKMM (manifest.yml + meta.yml with ZSTD assets) & BCML (.bnp diff logs)
        if (low == "manifest.yml" || endsWithLow(low, "/manifest.yml")) hasManifestYml = true;
        if (low == "meta.yml" || endsWithLow(low, "/meta.yml")) hasMetaYml = true;
        if (low.find("logs/rstb.json") != std::string::npos ||
            low.find("logs/actorinfo.yml") != std::string::npos ||
            low.find("logs/texts.json") != std::string::npos ||
            low.find("logs/gamedata.yml") != std::string::npos ||
            low.find("logs/savedata.yml") != std::string::npos ||
            low.find("logs/packs.json") != std::string::npos ||
            low.find("logs/deepmerge.aamp") != std::string::npos ||
            low.find("logs/shop.aamp") != std::string::npos ||
            endsWithLow(low, ".bnp") || endsWithLow(low, ".tkcl")) {
            hasBcmlLogs = true;
        }

        // Check PC / non-Switch executables, UE5 PC plugins, PC mod loaders, or Windows-cooked paks
        if (endsWithLow(low, ".exe") || endsWithLow(low, ".dll") ||
            endsWithLow(low, ".msi") || endsWithLow(low, ".bat") ||
            endsWithLow(low, ".cmd") || endsWithLow(low, ".asi") ||
            endsWithLow(low, ".vpk") || endsWithLow(low, ".wua") ||
            endsWithLow(low, ".cia") || endsWithLow(low, ".3dsx") ||
            endsWithLow(low, ".uplugin") ||
            endsWithLow(low, ".addon64") || endsWithLow(low, ".addon32") ||
            endsWithLow(low, "modconfig.json") ||
            endsWithLow(low, "sewer56.update.metadata.json") ||
            endsWithLow(low, "-windows.pak") || endsWithLow(low, "-windows.ucas") ||
            endsWithLow(low, "-windows.utoc") || endsWithLow(low, "_windows.pak") ||
            endsWithLow(low, "_windows.ucas") || endsWithLow(low, "_windows.utoc") ||
            low.find("bepinex/") != std::string::npos ||
            low.find("melonloader/") != std::string::npos ||
            low.find("reframework/") != std::string::npos ||
            low.find("ue4ss/") != std::string::npos ||
            low.find("dsts-loader/") != std::string::npos ||
            low.find("reloaded-ii/") != std::string::npos ||
            low.find("binaries/win64") != std::string::npos ||
            low.find("binaries/win32") != std::string::npos ||
            low.find("paks/windows/") != std::string::npos ||
            low.find("windowsnoeditor") != std::string::npos ||
            low.find("-win64") != std::string::npos ||
            low.find("_win64") != std::string::npos ||
            low.find("scripts/main.lua") != std::string::npos) {
            file.hasPcFiles = true;
            continue;
        }

        if (low.find("ultimate/mods/") != std::string::npos) {
            file.hasArcropolis = true;
            hasExplicitUltimateMods = true;
        }
        if (low.find("content/paks/") != std::string::npos &&
            low.find("paks/windows/") == std::string::npos &&
            (endsWithLow(low, ".pak") || endsWithLow(low, ".ucas") || endsWithLow(low, ".utoc"))) {
            file.hasUnrealPak = true;
        }
        if (endsWithLow(low, ".pak") &&
            (isUnrealTid || low.find("-switch") != std::string::npos)) {
            file.hasUnrealPak = true;
        }
        if (endsWithLow(low, ".pchtxt")) file.hasPchtxt = true;
        if (endsWithLow(low, ".ips")) file.hasExefsPatches = true;
        if (low.find("menu.sarc") != std::string::npos || low.find("common.sarc") != std::string::npos) {
            hasMenuSarc = true;
        }
        if (endsWithLow(low, ".png")) {
            if (low.find("tc_chara") != std::string::npos ||
                low.find("tc_mapchara") != std::string::npos ||
                low.find("tc_edchara") != std::string::npos ||
                low.find("tc_kp_") != std::string::npos ||
                low.find("/icons/") != std::string::npos ||
                low.rfind("icons/", 0) == 0 ||
                low.find("ui textures/") != std::string::npos ||
                low.find("ui/cmn/") != std::string::npos) {
                hasLoosePngIcons = true;
            }
        }

        // Split path segments to check canonical Atmosphere / Switch roots
        bool hasKnownDirSeg = false;
        size_t pos = 0;
        while (pos < low.size()) {
            size_t next = low.find('/', pos);
            std::string seg = (next == std::string::npos) ? low.substr(pos) : low.substr(pos, next - pos);
            bool isDirSeg = (next != std::string::npos);
            pos = (next == std::string::npos) ? low.size() : next + 1;

            if (seg == "romfs" || seg == "romfslite" || seg == "romfs.bin") file.hasRomfs = true;
            else if (seg == "exefs") file.hasExefs = true;
            else if (seg == "exefs_patches" || seg == "nro_patches") file.hasExefsPatches = true;
            else if (seg == "cheats") file.hasCheats = true;
            else if (isSmash && (seg == "fighter" || seg == "stage" || seg == "sound" ||
                                 seg == "effect" || seg == "camera" || seg == "config.json" ||
                                 seg == "info.toml" || seg == "ui_chara_db.prc")) {
                file.hasArcropolis = true;
            } else if (isDirSeg && isKnownBareRomfsSegment(seg)) {
                hasKnownDirSeg = true;
            }
        }

        if (hasKnownDirSeg && isSwitchAssetExtLow(low)) {
            file.hasBareRomfs = true;
        }
    }

    file.hasLooseUiIcons = hasLoosePngIcons && !hasMenuSarc;

    bool isUkmmPkg = hasManifestYml && hasMetaYml;
    if (hasBcmlLogs || isUkmmPkg) {
        file.hasPcFiles = true;
        file.hasPcModManagerPkg = true;
    }

    bool isDirectSwitch = !file.hasPcModManagerPkg &&
                          (file.hasRomfs || file.hasExefs || file.hasExefsPatches ||
                           file.hasCheats || file.hasPchtxt || hasExplicitUltimateMods);
    bool isAutoAdapt = !file.hasPcFiles && !file.hasPcModManagerPkg &&
                       (file.hasArcropolis || file.hasUnrealPak || file.hasBareRomfs);

    std::string summary;
    auto addTag = [&](const char* tag) {
        if (!summary.empty()) summary += " ";
        summary += tag;
    };

    if (isDirectSwitch) {
        file.compatibility = api::mod::StoreFileCompat::Compatible;
        if (file.hasRomfs) addTag("[romfs]");
        if (file.hasExefs) addTag("[exefs]");
        if (file.hasExefsPatches) addTag("[patches]");
        if (file.hasPchtxt) addTag("[pchtxt->IPS]");
        if (file.hasCheats) addTag("[cheats]");
        if (hasExplicitUltimateMods) addTag("[ARCropolis]");
    } else if (isAutoAdapt) {
        file.compatibility = api::mod::StoreFileCompat::AutoAdapt;
        if (file.hasArcropolis) addTag("[ARCropolis]");
        if (file.hasUnrealPak) addTag("[UE4 .pak]");
        if (file.hasBareRomfs) addTag("[romfs auto]");
    } else {
        file.compatibility = api::mod::StoreFileCompat::Incompatible;
        if (hasBcmlLogs || endsWithLow(toLowerCopy(file.fileName), ".bnp")) addTag("[BCML .bnp]");
        else if (isUkmmPkg) addTag("[UKMM]");
        else if (endsWithLow(toLowerCopy(file.fileName), ".tkcl")) addTag("[TKMM .tkcl]");
        else if (file.hasPcFiles) addTag("[PC]");
    }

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

    std::string stripped = stripSwitchEditionSuffixes(cleaned);
    if (stripped.empty()) stripped = cleaned;

    auto queryTokens = extractCoreTokens(stripped);
    std::string queryNorm = foldForSearch(stripped);
    std::unordered_set<std::string> queryNumTokens;
    for (const auto& t : queryTokens) {
        if (std::all_of(t.begin(), t.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
            queryNumTokens.insert(t);
        }
    }

    auto scoreRecord = [&](int id, const std::string& rawName) -> int {
        // Hard-reject GameBanana's generic "Nintendo Switch" console/hardware page (6384)
        // and any explicit non-Switch platform entry like "(PC)", "(Wii U)", "(3DS)".
        if (id <= 0 || id == 6384) return -1;
        if (isExplicitNonSwitchGameName(rawName)) return -1;

        std::string candClean = stripSwitchEditionSuffixes(cleanTitleForSearch(rawName));
        if (candClean.empty()) return -1;
        auto candTokens = extractCoreTokens(candClean);
        if (candTokens.empty() || queryTokens.empty()) return -1;

        std::unordered_set<std::string> candSet(candTokens.begin(), candTokens.end());
        int matches = 0;
        for (const auto& qt : queryTokens) {
            if (candSet.count(qt) > 0) matches++;
        }
        if (matches == 0) return -1;
        if (queryTokens.size() >= 2 && matches < 2 && matches * 2 < static_cast<int>(queryTokens.size())) {
            return -1;
        }

        int score = (matches * 100) / static_cast<int>(queryTokens.size()) +
                    (matches * 40) / static_cast<int>(candTokens.size());

        // Exact normalized title match gets a strong bonus
        if (foldForSearch(candClean) == queryNorm) {
            score += 100;
        }

        // Penalize sequel-number mismatches (e.g. Splatoon 2 vs Splatoon 3)
        if (!queryNumTokens.empty()) {
            bool hasDifferentNumber = false;
            for (const auto& ct : candTokens) {
                if (std::all_of(ct.begin(), ct.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; }) &&
                    queryNumTokens.count(ct) == 0) {
                    hasDifferentNumber = true;
                    break;
                }
            }
            if (hasDifferentNumber) score -= 120;
        }

        // Prefer dedicated "(Switch)" GameBanana page ONLY after the core game title matched
        std::string lowRaw = toLowerCopy(rawName);
        if (lowRaw.find("switch") != std::string::npos) {
            score += 25;
        }

        return score;
    };

    auto tryQuery = [&](const std::string& url) -> int {
        auto resp = gbGet(url, token);
        if (token.stop_requested() || !api::utils::isOk(resp)) return 0;

        yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
        if (!doc) return 0;

        int bestId = 0;
        int bestScore = 59; // Minimum score threshold to reject unrelated matches
        yyjson_val* root = yyjson_doc_get_root(doc);
        yyjson_val* records = root ? yyjson_obj_get(root, "_aRecords") : nullptr;
        if (records && yyjson_is_arr(records)) {
            size_t idx, max;
            yyjson_val* rec;
            yyjson_arr_foreach(records, idx, max, rec) {
                int id = static_cast<int>(jsonInt64(rec, "_idRow", 0));
                std::string rawName = jsonStr(rec, "_sName");
                int sc = scoreRecord(id, rawName);
                if (sc > bestScore) {
                    bestScore = sc;
                    bestId = id;
                }
            }
        }

        yyjson_doc_free(doc);
        return bestId;
    };

    // Build deduplicated search candidates in priority order
    std::vector<std::string> candidates;
    auto addCand = [&](const std::string& s) {
        if (s.empty()) return;
        for (const auto& existing : candidates) {
            if (existing == s) return;
        }
        candidates.push_back(s);
    };

    addCand(stripped);
    std::string foldedStripped = textClean::sanitizeFat32Name(stripped, 0, true, false);
    addCand(foldedStripped);
    addCand(cleaned);
    std::string noEdition = stripSecondaryEditionSuffix(stripped);
    addCand(noEdition);

    // 1. Try fast exact/prefix NameMatch endpoint for each candidate (SimpleModDownloader pattern)
    for (const auto& cand : candidates) {
        if (token.stop_requested()) return 0;
        int gbId = tryQuery(std::string(GB_API_BASE) + "/Util/Game/NameMatch?_sName=" + http::escape(cand));
        if (gbId > 0) return gbId;
    }

    // 2. Fallback to scored GameBanana Search/Results (clean title first, then Switch disambiguation)
    std::string primary = !foldedStripped.empty() ? foldedStripped : stripped;
    int gbId = tryQuery(std::string(GB_API_BASE) + "/Util/Search/Results?_sModelName=Game&_sOrder=best_match&_sSearchString=" + http::escape(primary));
    if (gbId > 0 || token.stop_requested()) return gbId;

    return tryQuery(std::string(GB_API_BASE) + "/Util/Search/Results?_sModelName=Game&_sOrder=best_match&_sSearchString=" + http::escape(primary) + "%20%28Switch%29");
}

int GameBananaProvider::resolveGameBananaId(const std::string& gameTid, const std::string& gameNameHint, std::stop_token token) {
    auto& tidMap = TidMapCache::instance();
    tidMap.ensureLoaded(token);

    // Read ground-truth English title from Switch NACP when the game is installed
    std::string englishName;
    uint64_t appId = format::appIdFromHex(gameTid);
    if (appId != 0) englishName = gameNacp::getEnglishName(appId);

    if (auto entry = tidMap.findByTid(gameTid)) {
        if (entry->gamebananaId > 0) {
            // Cross-check curated/cached TID map entry against the console's real NACP title so a wrong
            // or regional TID collision (e.g. Kirby vs Luigi's Mansion 3) can never load the wrong game.
            if (englishName.empty() || titlesLooselyMatch(entry->name, englishName)) {
                return entry->gamebananaId;
            }
            appLog::warn("GameBanana", "TID map mismatch for " + gameTid + ": map='" + entry->name +
                         "' vs NACP='" + englishName + "' -> resolving live by NACP name");
        }
    }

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

            // Always prefer ground-truth NACP title from the Switch for installed games
            // (matches SimpleModDownloader behavior so curated TID maps can never rename a game wrongly)
            auto meta = gameNacp::getGameNACP(appId);
            std::string name = !meta.name.empty() ? meta.name : gameNacp::getEnglishName(appId);
            if (name.empty()) {
                if (auto mapped = tidMap.findByTid(tid)) {
                    name = mapped->name;
                }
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
    uint64_t appId = format::appIdFromHex(tid);
    if (appId != 0) {
        auto meta = gameNacp::getGameNACP(appId);
        if (!meta.name.empty()) return {true, "", std::move(meta.name)};
        std::string name = gameNacp::getEnglishName(appId);
        if (!name.empty()) return {true, "", std::move(name)};
    }

    auto& tidMap = TidMapCache::instance();
    tidMap.ensureLoaded(token);
    if (auto entry = tidMap.findByTid(tid)) {
        if (!entry->name.empty()) return {true, "", entry->name};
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

    constexpr auto CATEGORY_CACHE_TTL = std::chrono::minutes(5);
    constexpr size_t MAX_CATEGORY_CACHE = 24;
    {
        auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(m_cacheMutex);
        auto it = m_categoryCache.find(gbId);
        if (it != m_categoryCache.end() && (now - it->second.fetchedAt) < CATEGORY_CACHE_TTL) {
            return it->second.result;
        }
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
    {
        std::lock_guard lock(m_cacheMutex);
        if (m_categoryCache.size() >= MAX_CATEGORY_CACHE) {
            m_categoryCache.clear();
        }
        m_categoryCache[gbId] = {std::chrono::steady_clock::now(), result};
    }
    return result;
}

/**
 * @brief Verified Switch-exclusive & dedicated "(Switch)" GameBanana game pages.
 *        These pages host Switch mods exclusively without BCML/UKMM PC-manager diff packs
 *        (BotW 6386 is intentionally excluded because >50% of its uploads are BCML .bnp /
 *        UKMM packages that require PC merging and must be filtered out under Switch Only).
 */
bool isKnownSwitchExclusiveGameId(int gbId) {
    static const std::unordered_set<int> kSwitchExclusiveGames = {
        7617,  // The Legend of Zelda: Tears of the Kingdom
        20511, // The Legend of Zelda: Echoes of Wisdom
        7562,  // The Legend of Zelda: Link's Awakening
        12657, // The Legend of Zelda: Skyward Sword HD
        6498,  // Super Smash Bros. Ultimate
        6507,  // Mario Kart 8 Deluxe
        6376,  // Super Mario Odyssey
        18604, // Super Mario Bros. Wonder
        8482,  // Super Mario 3D World + Bowser's Fury
        8481,  // Super Mario 3D All-Stars
        7348,  // Super Mario Maker 2
        18647, // Super Mario RPG
        6886,  // New Super Mario Bros. U Deluxe
        16585, // Mario Strikers: Battle League
        20512, // Super Mario Party Jamboree
        14332, // Mario Party Superstars
        20508, // Mario & Luigi: Brothership
        23582, // Pokemon Legends: Z-A
        17220, // Pokemon Scarlet / Violet
        15053, // Pokemon Legends: Arceus
        7676,  // Pokemon Sword / Shield
        14783, // Pokemon Brilliant Diamond / Shining Pearl
        7923,  // Animal Crossing: New Horizons
        15056, // Splatoon 3
        6383,  // Splatoon 2
        17832, // Fire Emblem Engage
        7492,  // Fire Emblem: Three Houses
        14275, // Metroid Dread
        17936, // Metroid Prime Remastered
        7242,  // Xenoblade Chronicles 2
        16871, // Xenoblade Chronicles 3
        8221,  // Xenoblade Chronicles: Definitive Edition
        15908, // Kirby and the Forgotten Land
        7659,  // Luigi's Mansion 3
        18712, // Pikmin 4
        17404, // Bayonetta 3
        7905,  // Yoshi's Crafted World
        19206, // Princess Peach: Showtime!
        7629,  // Astral Chain
        17088, // Monster Hunter Generations Ultimate
        14036, // Dragon Ball FighterZ (Switch)
        17354, // Persona 5 Royal (Switch)
        17497, // Sonic Frontiers (Switch)
        14794, // Stardew Valley (Switch)
    };
    return kSwitchExclusiveGames.count(gbId) > 0;
}

bool isKnownMixedPcGameId(int gbId) {
    // 100% live-verified GameBanana multi-platform Game IDs where PC mods dominate page 1
    static const std::unordered_set<int> kMixedPcGames = {
        21179, // Dragon Ball: Sparking! ZERO
        8609,  // Hollow Knight
        23332, // Hollow Knight: Silksong
        8898,  // Monster Hunter Rise
        6460,  // Celeste
        8720,  // Hades
        5937,  // Stardew Valley (PC)
        5506,  // UNDERTALE (PC)
        6755,  // DELTARUNE
        6045,  // Sonic Mania
        6138,  // Cuphead
        16951, // Persona 5 Royal (PC)
        15779, // Sonic Frontiers (PC)
        6246,  // Dragon Ball FighterZ (PC)
        6119,  // DRAGON BALL XENOVERSE 2 (PC)
        12710, // Risk of Rain 2
        21640, // Sonic Racing: CrossWorlds
        23494, // Digimon Story Time Stranger
        11534, // GUILTY GEAR -STRIVE-
        18961, // Red Dead Redemption
    };
    return kMixedPcGames.count(gbId) > 0;
}

struct BatchFilterStats {
    int totalInput = 0;
    int keptCount = 0;
    int pcRejectedCount = 0;
    int unknownKeptCount = 0;
};

/**
 * @brief Filter a page of mods using 2 fast batched GameBanana Core API calls:
 *        1) Mod -> Files().aFiles() (resolve up to 3 file IDs per mod)
 *        2) File -> aFlattenedFileList() (verify real Switch archive structure)
 */
void filterSwitchCompatibleBatch(
    std::vector<api::mod::ModList>& mods,
    const std::string& gameTid,
    bool strictPcMixedGame,
    BatchFilterStats* outStats,
    std::stop_token token) {

    if (outStats) *outStats = {};
    if (mods.empty() || token.stop_requested()) return;
    if (outStats) outStats->totalInput = static_cast<int>(mods.size());

    // 1. Batch query file IDs for all mods on this page
    std::string url1 = "https://api.gamebanana.com/Core/Item/Data?";
    for (size_t i = 0; i < mods.size(); ++i) {
        if (i > 0) url1 += "&";
        url1 += "itemtype%5B" + std::to_string(i) + "%5D=Mod&itemid%5B" +
                std::to_string(i) + "%5D=" + std::to_string(mods[i].modId) +
                "&fields%5B" + std::to_string(i) + "%5D=Files().aFiles()";
    }

    auto resp1 = gbGet(url1, token);
    if (token.stop_requested()) return;
    if (!api::utils::isOk(resp1) || resp1.body.empty()) {
        // Fail-open on Switch games so transient Core API blips don't blank the store
        if (strictPcMixedGame) mods.clear();
        if (outStats) outStats->keptCount = static_cast<int>(mods.size());
        return;
    }

    yyjson_doc* doc1 = yyjson_read(reinterpret_cast<const char*>(resp1.body.data()), resp1.body.size(), 0);
    if (!doc1) {
        if (strictPcMixedGame) mods.clear();
        if (outStats) outStats->keptCount = static_cast<int>(mods.size());
        return;
    }

    struct ModFileRef {
        size_t modIdx;
        std::string fileId;
        std::string fileName;
    };
    std::vector<ModFileRef> fileRefs;
    fileRefs.reserve(mods.size() * 3);
    std::vector<bool> modSawPc(mods.size(), false);

    yyjson_val* root1 = yyjson_doc_get_root(doc1);
    if (root1 && yyjson_is_arr(root1)) {
        size_t n = std::min(mods.size(), yyjson_arr_size(root1));
        for (size_t i = 0; i < n; ++i) {
            yyjson_val* modEntry = yyjson_arr_get(root1, i);
            yyjson_val* filesMap = (modEntry && yyjson_is_arr(modEntry)) ? yyjson_arr_get(modEntry, 0) : nullptr;
            if (!filesMap || !yyjson_is_obj(filesMap)) continue;

            size_t fIdx, fMax;
            yyjson_val* fk;
            yyjson_val* fv;
            int addedForMod = 0;
            yyjson_obj_foreach(filesMap, fIdx, fMax, fk, fv) {
                if (addedForMod >= 3) break; // Inspect up to 3 non-BCML files per mod
                std::string fname = jsonStr(fv, "_sFile");
                if (isPcModManagerArchiveFileName(fname)) {
                    // Reject BCML .bnp / TKMM .tkcl immediately without wasting a Core API call
                    modSawPc[i] = true;
                    continue;
                }
                std::string fid;
                int64_t rowId = jsonInt64(fv, "_idRow", 0);
                if (rowId > 0) fid = std::to_string(rowId);
                else if (fk && yyjson_is_str(fk)) fid = yyjson_get_str(fk);
                if (!fid.empty()) {
                    fileRefs.push_back({i, std::move(fid), std::move(fname)});
                    addedForMod++;
                }
            }
        }
    }
    yyjson_doc_free(doc1);

    if (fileRefs.empty()) {
        // If every file on this page was rejected as .bnp/.tkcl (or no files exist), drop rejected mods
        std::vector<api::mod::ModList> kept;
        int pcRej = 0;
        for (size_t i = 0; i < mods.size(); ++i) {
            if (modSawPc[i] || strictPcMixedGame) {
                pcRej++;
            } else {
                kept.push_back(std::move(mods[i]));
            }
        }
        mods = std::move(kept);
        if (outStats) {
            outStats->keptCount = static_cast<int>(mods.size());
            outStats->pcRejectedCount = pcRej;
        }
        return;
    }

    // 2. Batch query aFlattenedFileList() in chunks of up to 20 files
    std::vector<bool> modKeep(mods.size(), false);
    std::vector<bool> modUnknownKeep(mods.size(), false);
    constexpr size_t CHUNK_SIZE = 20;

    for (size_t offset = 0; offset < fileRefs.size(); offset += CHUNK_SIZE) {
        if (token.stop_requested()) return;
        size_t count = std::min(CHUNK_SIZE, fileRefs.size() - offset);

        std::string url2 = "https://api.gamebanana.com/Core/Item/Data?";
        for (size_t j = 0; j < count; ++j) {
            if (j > 0) url2 += "&";
            url2 += "itemtype%5B" + std::to_string(j) + "%5D=File&itemid%5B" +
                    std::to_string(j) + "%5D=" + fileRefs[offset + j].fileId +
                    "&fields%5B" + std::to_string(j) + "%5D=aFlattenedFileList()";
        }

        auto resp2 = gbGet(url2, token);
        if (token.stop_requested()) return;
        if (!api::utils::isOk(resp2) || resp2.body.empty()) {
            if (!strictPcMixedGame) {
                for (size_t j = 0; j < count; ++j) modKeep[fileRefs[offset + j].modIdx] = true;
            }
            continue;
        }

        yyjson_doc* doc2 = yyjson_read(reinterpret_cast<const char*>(resp2.body.data()), resp2.body.size(), 0);
        if (!doc2) {
            if (!strictPcMixedGame) {
                for (size_t j = 0; j < count; ++j) modKeep[fileRefs[offset + j].modIdx] = true;
            }
            continue;
        }

        yyjson_val* root2 = yyjson_doc_get_root(doc2);
        if (root2 && yyjson_is_arr(root2)) {
            size_t m = std::min(count, yyjson_arr_size(root2));
            for (size_t j = 0; j < m; ++j) {
                size_t modIdx = fileRefs[offset + j].modIdx;
                if (modKeep[modIdx]) continue; // Already confirmed compatible via an earlier file

                yyjson_val* entryVal = yyjson_arr_get(root2, j);
                api::mod::StoreFileInfo probe;
                probe.gameTidHint = gameTid;
                probe.fileName = fileRefs[offset + j].fileName;
                if (entryVal) analyzeFlattenedFileList(entryVal, probe);

                if (probe.compatibility == api::mod::StoreFileCompat::Compatible ||
                    probe.compatibility == api::mod::StoreFileCompat::AutoAdapt) {
                    modKeep[modIdx] = true;
                } else if (probe.hasPcFiles) {
                    modSawPc[modIdx] = true;
                } else if (!strictPcMixedGame && probe.compatibility == api::mod::StoreFileCompat::Unknown) {
                    // Keep unindexed large archives on Switch-first pages (unless another file proved PC-only)
                    modUnknownKeep[modIdx] = true;
                }
            }
        }
        yyjson_doc_free(doc2);
    }

    std::vector<api::mod::ModList> filtered;
    filtered.reserve(mods.size());
    int pcRejected = 0;
    int unkKept = 0;
    for (size_t i = 0; i < mods.size(); ++i) {
        if (modKeep[i]) {
            filtered.push_back(std::move(mods[i]));
        } else if (modUnknownKeep[i] && !modSawPc[i]) {
            filtered.push_back(std::move(mods[i]));
            unkKept++;
        } else if (modSawPc[i]) {
            pcRejected++;
        }
    }
    mods = std::move(filtered);
    if (outStats) {
        outStats->keptCount = static_cast<int>(mods.size());
        outStats->pcRejectedCount = pcRejected;
        outStats->unknownKeptCount = unkKept;
    }
}

api::mod::ModListResult GameBananaProvider::fetchModList(const StoreModQuery& query, std::stop_token token) {
    api::mod::ModListResult result;
    result.gameTid = query.gameTid;
    result.gameName = query.gameNameHint;

    int gbId = resolveGameBananaId(query.gameTid, query.gameNameHint, token);
    if (token.stop_requested()) return result;
    if (gbId <= 0) {
        if (query.page == 1) {
            appLog::warn("GameBanana", "No GameBanana match for " + query.gameTid + " ('" + query.gameNameHint + "')");
        }
        result.success = true;
        result.total = 0;
        return result;
    }

    int perPage = std::clamp(query.limit, 1, 50);
    std::string sortParam = mapSortParam(query.sort);

    // Fast in-memory TTL cache for repeat page opens, search resets, and Y source cycling
    constexpr auto MODLIST_CACHE_TTL = std::chrono::minutes(3);
    constexpr size_t MAX_MODLIST_CACHE = 24;
    const std::string cacheKey = std::to_string(gbId) + "|" + query.gameTid + "|" +
                                 std::to_string(query.page) + "|" + std::to_string(perPage) + "|" +
                                 sortParam + "|" + query.categoryId + "|" + query.keyword + "|" +
                                 (query.switchOnly ? "1" : "0");
    {
        auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(m_cacheMutex);
        auto it = m_modListCache.find(cacheKey);
        if (it != m_modListCache.end() && (now - it->second.fetchedAt) < MODLIST_CACHE_TTL) {
            auto cached = it->second.result;
            cached.gameName = query.gameNameHint;
            if (query.page == 1) {
                appLog::info("GameBanana", "Resolved " + query.gameTid + " -> gbId=" + std::to_string(gbId) +
                             " (returned=" + std::to_string(cached.list.size()) +
                             ", total=" + std::to_string(cached.total) + ", cached=1)");
            }
            return cached;
        }
    }
    bool mixedPcGame = isKnownMixedPcGameId(gbId);
    if (!mixedPcGame) {
        std::lock_guard lock(m_cacheMutex);
        mixedPcGame = m_detectedMixedPcGames.count(gbId) > 0;
    }
    bool useSwitchSubfeed = query.switchOnly && mixedPcGame &&
                            (toLowerCopy(query.keyword).find("switch") == std::string::npos);

    struct RawPage {
        bool ok = false;
        bool isComplete = true;
        int total = 0;
        std::string error;
        std::vector<api::mod::ModList> list;
    };

    auto fetchRawPage = [&](int pageNum, bool forceSwitchSubfeed) -> RawPage {
        RawPage out;
        std::string url;
        if (forceSwitchSubfeed) {
            std::string kw = query.keyword.empty() ? "Switch" : (query.keyword + " Switch");
            url = std::string(GB_API_BASE) + "/Game/" + std::to_string(gbId) +
                  "/Subfeed?_nPage=" + std::to_string(pageNum) +
                  "&_nPerpage=" + std::to_string(perPage) +
                  "&_sName=" + http::escape(kw) +
                  "&_csvModelInclusions=Mod";
        } else if (!query.keyword.empty()) {
            // Subfeed supports _sName search but rejects Generic_* _sSort values with HTTP 400
            url = std::string(GB_API_BASE) + "/Game/" + std::to_string(gbId) +
                  "/Subfeed?_nPage=" + std::to_string(pageNum) +
                  "&_nPerpage=" + std::to_string(perPage) +
                  "&_sName=" + http::escape(query.keyword) +
                  "&_csvModelInclusions=Mod";
        } else if (!query.categoryId.empty()) {
            url = std::string(GB_API_BASE) + "/Mod/Index?_nPerpage=" + std::to_string(perPage) +
                  "&_nPage=" + std::to_string(pageNum) +
                  "&_aFilters%5BGeneric_Category%5D=" + http::escape(query.categoryId) +
                  "&_sSort=" + sortParam;
        } else {
            url = std::string(GB_API_BASE) + "/Mod/Index?_nPerpage=" + std::to_string(perPage) +
                  "&_nPage=" + std::to_string(pageNum) +
                  "&_aFilters%5BGeneric_Game%5D=" + std::to_string(gbId) +
                  "&_sSort=" + sortParam;
        }

        auto resp = gbGet(url, token);
        if (token.stop_requested()) return out;
        if (!api::utils::isOk(resp)) {
            out.error = api::utils::responseErrorMessage(resp);
            return out;
        }

        yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
        if (!doc) {
            out.error = api::utils::getParseErrorMessage();
            return out;
        }

        yyjson_val* root = yyjson_doc_get_root(doc);
        yyjson_val* meta = root ? yyjson_obj_get(root, "_aMetadata") : nullptr;
        yyjson_val* records = root ? yyjson_obj_get(root, "_aRecords") : nullptr;

        out.total = static_cast<int>(jsonInt64(meta, "_nRecordCount", 0));
        yyjson_val* completeVal = meta ? yyjson_obj_get(meta, "_bIsComplete") : nullptr;
        bool metaComplete = completeVal && yyjson_is_bool(completeVal) && yyjson_get_bool(completeVal);

        int rawCount = 0;
        if (records && yyjson_is_arr(records)) {
            rawCount = static_cast<int>(yyjson_arr_size(records));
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

                out.list.push_back(std::move(mod));
            }
        }

        out.isComplete = metaComplete || rawCount < perPage || (out.total > 0 && pageNum * perPage >= out.total);
        yyjson_doc_free(doc);
        out.ok = true;
        return out;
    };

    auto raw = fetchRawPage(query.page, useSwitchSubfeed);
    if (token.stop_requested()) return result;
    if (!raw.ok) {
        result.error = std::move(raw.error);
        return result;
    }

    // Subfeed (text search / Switch subfeed) ignores _sSort; order each page by last update ourselves
    // so "Recently Updated" stays meaningful while searching. ISO-8601 UTC strings sort lexicographically.
    bool usedSubfeed = useSwitchSubfeed || !query.keyword.empty();
    auto sortPageIfNeeded = [&](std::vector<api::mod::ModList>& list) {
        if (!usedSubfeed) return;
        if (query.sort == "download") {
            std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.downloadCount > b.downloadCount; });
        } else if (query.sort == "like") {
            std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.likeCount > b.likeCount; });
        } else {
            std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.uploadTime > b.uploadTime; });
        }
    };

    bool switchExclusiveGame = isKnownSwitchExclusiveGameId(gbId);
    if (query.switchOnly && !switchExclusiveGame) {
        BatchFilterStats stats;
        filterSwitchCompatibleBatch(raw.list, query.gameTid, mixedPcGame, &stats, token);
        if (token.stop_requested()) return result;

        // Auto-detect unknown PC-dominated multi-platform games dynamically:
        // if page 1 returned mods (PC executables OR non-Switch mod-loader archives) and zero Switch-compatible
        // mods survived filtering, switch to the _sName=Switch subfeed so Switch ports surface immediately.
        if (!useSwitchSubfeed && query.page == 1 && raw.list.empty() &&
            (stats.pcRejectedCount > 0 || stats.totalInput >= 3) &&
            (toLowerCopy(query.keyword).find("switch") == std::string::npos)) {
            {
                std::lock_guard lock(m_cacheMutex);
                m_detectedMixedPcGames.insert(gbId);
            }
            mixedPcGame = true;
            useSwitchSubfeed = true;
            auto retryRaw = fetchRawPage(1, true);
            if (retryRaw.ok && !token.stop_requested()) {
                filterSwitchCompatibleBatch(retryRaw.list, query.gameTid, true, &stats, token);
                raw = std::move(retryRaw);
            }
        }

        // A page may come back empty after filtering while more backend pages exist: hasMore tells StoreModList to
        // keep asking. (Merging pages 2-3 into page 1 here made the grid show their mods twice.)
        result.hasExplicitMore = true;
        result.hasMore = !raw.isComplete;
        result.total = raw.isComplete ? static_cast<int>(raw.list.size()) : raw.total;
    } else {
        result.total = raw.total;
        if (result.total == 0 && !raw.list.empty()) {
            result.total = static_cast<int>(raw.list.size());
        }
    }

    usedSubfeed = usedSubfeed || useSwitchSubfeed;
    sortPageIfNeeded(raw.list);
    result.list = std::move(raw.list);
    result.success = true;
    {
        std::lock_guard lock(m_cacheMutex);
        if (m_modListCache.size() >= MAX_MODLIST_CACHE) {
            m_modListCache.clear();
        }
        m_modListCache[cacheKey] = {std::chrono::steady_clock::now(), result};
    }
    if (query.page == 1) {
        appLog::info("GameBanana", "Resolved " + query.gameTid + " -> gbId=" + std::to_string(gbId) +
                     " (returned=" + std::to_string(result.list.size()) +
                     ", total=" + std::to_string(result.total) +
                     (switchExclusiveGame ? ", fastPath=1" : "") +
                     (useSwitchSubfeed ? ", switchSubfeed=1" : "") + ")");
    }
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
    int64_t newestFileTs = 0;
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
            info.gameTidHint = request.gameTid;
            info.fileSize = jsonInt64(f, "_nFilesize", 0);
            info.checksum = jsonStr(f, "_sMd5Checksum");
            info.dateAdded = unixToIsoUtc(jsonInt64(f, "_tsDateAdded", 0));
            info.description = htmlToPlainText(jsonStr(f, "_sDescription"));
            yyjson_val* archivedVal = yyjson_obj_get(f, "_bIsArchived");
            info.isArchived = archivedVal && yyjson_get_bool(archivedVal);

            if (!info.downloadUrl.empty()) {
                newestFileTs = std::max<int64_t>(newestFileTs, jsonInt64(f, "_tsDateAdded", 0));
                d.files.push_back(std::move(info));
            }
        }
    }

    // Old uploads stay listed next to the current ones: show the current files first
    std::stable_partition(d.files.begin(), d.files.end(), [](const api::mod::StoreFileInfo& f) { return !f.isArchived; });
    for (const auto& f : d.files) {
        if (d.fileSize == 0 && f.fileSize > 0) d.fileSize = f.fileSize;
        if (d.fileCrc32.empty() && !f.checksum.empty()) d.fileCrc32 = f.checksum.substr(0, std::min<size_t>(f.checksum.size(), 8));
    }

    // Authors who moved distribution elsewhere keep posting updates without uploading files: flag it so the
    // "updated X ago" header isn't mistaken for the age of the downloads
    int64_t updatedTs = jsonInt64(root, "_tsDateUpdated", 0);
    if (updatedTs > 0) d.latestUpdateTime = unixToIsoUtc(updatedTs);
    d.filesBehindUpdate = newestFileTs > 0 && updatedTs > newestFileTs + 24 * 3600;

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

    // Fast local rejection for PC mod-manager differential packages (.bnp BCML / .tkcl TKMM)
    if (isPcModManagerArchiveFileName(file.fileName)) {
        file.hasPcFiles = true;
        file.hasPcModManagerPkg = true;
        file.compatibility = api::mod::StoreFileCompat::Incompatible;
        file.compatibilitySummary = endsWithLow(toLowerCopy(file.fileName), ".bnp") ? "[BCML .bnp]" : "[TKMM .tkcl]";
        file.structureChecked = true;
        return false;
    }

    constexpr auto FILE_INSPECT_TTL = std::chrono::minutes(10);
    constexpr size_t MAX_FILE_INSPECT_CACHE = 256;
    const std::string cacheKey = file.fileId + "|" + file.gameTidHint;
    {
        auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(m_cacheMutex);
        auto it = m_fileInspectCache.find(cacheKey);
        if (it != m_fileInspectCache.end() && (now - it->second.fetchedAt) < FILE_INSPECT_TTL) {
            const auto& c = it->second;
            file.compatibility = c.compatibility;
            file.compatibilitySummary = c.compatibilitySummary;
            file.hasRomfs = c.hasRomfs;
            file.hasExefs = c.hasExefs;
            file.hasExefsPatches = c.hasExefsPatches;
            file.hasCheats = c.hasCheats;
            file.hasPchtxt = c.hasPchtxt;
            file.hasArcropolis = c.hasArcropolis;
            file.hasUnrealPak = c.hasUnrealPak;
            file.hasBareRomfs = c.hasBareRomfs;
            file.hasPcFiles = c.hasPcFiles;
            file.hasPcModManagerPkg = c.hasPcModManagerPkg;
            file.hasLooseUiIcons = c.hasLooseUiIcons;
            file.structureChecked = true;
            return file.compatibility == api::mod::StoreFileCompat::Compatible ||
                   file.compatibility == api::mod::StoreFileCompat::AutoAdapt;
        }
    }

    // Live-verified GameBanana Core API endpoint returning the archive's flattened file paths
    std::string url = "https://api.gamebanana.com/Core/Item/Data?itemtype=File&itemid=" +
                      file.fileId + "&fields=aFlattenedFileList()";
    auto resp = gbGet(url, token);
    if (token.stop_requested() || !api::utils::isOk(resp) || resp.body.empty()) {
        file.compatibility = api::mod::StoreFileCompat::Unknown;
        file.structureChecked = true;
        return false;
    }

    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
    if (!doc) {
        file.compatibility = api::mod::StoreFileCompat::Unknown;
        file.structureChecked = true;
        return false;
    }

    yyjson_val* root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_arr(root)) {
        analyzeFlattenedFileList(root, file);
    } else {
        file.compatibility = api::mod::StoreFileCompat::Unknown;
        file.structureChecked = true;
    }

    yyjson_doc_free(doc);
    if (file.structureChecked && file.compatibility != api::mod::StoreFileCompat::Unknown) {
        std::lock_guard lock(m_cacheMutex);
        if (m_fileInspectCache.size() >= MAX_FILE_INSPECT_CACHE) {
            m_fileInspectCache.clear();
        }
        m_fileInspectCache[cacheKey] = {
            std::chrono::steady_clock::now(),
            file.compatibility,
            file.compatibilitySummary,
            file.hasRomfs,
            file.hasExefs,
            file.hasExefsPatches,
            file.hasCheats,
            file.hasPchtxt,
            file.hasArcropolis,
            file.hasUnrealPak,
            file.hasBareRomfs,
            file.hasPcFiles,
            file.hasPcModManagerPkg,
            file.hasLooseUiIcons
        };
    }
    return file.compatibility == api::mod::StoreFileCompat::Compatible ||
           file.compatibility == api::mod::StoreFileCompat::AutoAdapt;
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

    // Hashing re-reads the file from the SD card: only size is checked for huge packs to avoid a long pause
    constexpr int64_t MAX_MD5_VERIFY_BYTES = 256LL * 1024 * 1024;

    for (int attempt = 0; attempt < 2; ++attempt) {
        auto resp = api::utils::downloadToFile(file.downloadUrl, destPath, progress, token);
        if (resp.cancelled || token.stop_requested()) return {false, ""};
        if (!api::utils::isOk(resp)) {
            std::string detail = brls::getStr("other/api/modDownloadFailed");
            if (resp.writeFailed) detail = resp.error;
            else if (resp.statusCode > 0) detail += " (HTTP " + std::to_string(resp.statusCode) + ")";
            else if (resp.networkCode != 0) detail += " (net " + std::to_string(resp.networkCode) + ")";
            appLog::warn("GameBanana", "Download failed for " + file.fileName + ": " + detail);
            return {false, std::move(detail)};
        }

        if (file.checksum.size() != 32) return {true, ""};
        int64_t size = fs::getFileSize(destPath);
        std::string problem;
        if (file.fileSize > 0 && size != file.fileSize) {
            problem = "size " + std::to_string(size) + ", expected " + std::to_string(file.fileSize);
        } else if (size <= MAX_MD5_VERIFY_BYTES) {
            std::string md5 = api::utils::md5OfFile(destPath, token);
            if (token.stop_requested()) return {false, ""};
            if (!md5.empty() && md5 != toLowerCopy(file.checksum)) problem = "md5 " + md5 + ", expected " + file.checksum;
        }
        if (problem.empty()) return {true, ""};
        appLog::warn("GameBanana", "Corrupted download of " + file.fileName + " (" + problem + ")" + (attempt == 0 ? ", trying again" : ""));
    }
    fs::deleteFile(destPath);
    return {false, brls::getStr("other/api/fileCorrupted")};
}

api::mod::ModUpdateCheckResult GameBananaProvider::checkModUpdates(
    const std::string&,
    const std::string& modsJson,
    std::stop_token token) {

    api::mod::ModUpdateCheckResult result;
    const auto installedMap = api::mod::parseUpdateCheckJson(modsJson);
    std::vector<std::pair<int, std::string>> installed(installedMap.begin(), installedMap.end());

    // Core/Item/Data answers per item, so a deleted mod does not fail the whole batch (apiv11 Mod/Multi does)
    constexpr size_t BATCH = 15;
    for (size_t start = 0; start < installed.size(); start += BATCH) {
        size_t end = std::min(installed.size(), start + BATCH);
        std::string url = "https://api.gamebanana.com/Core/Item/Data?";
        for (size_t i = start; i < end; ++i) {
            if (i > start) url += "&";
            url += "itemtype%5B%5D=Mod&itemid%5B%5D=" + std::to_string(installed[i].first) + "&fields%5B%5D=Files().aFiles()";
        }
        auto resp = gbGet(url, token);
        if (token.stop_requested()) return result;
        if (!api::utils::isOk(resp)) {
            appLog::warn("GameBanana", "Update check failed (HTTP " + std::to_string(resp.statusCode) + ")");
            return result;
        }

        yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(resp.body.data()), resp.body.size(), 0);
        yyjson_val* root = doc ? yyjson_doc_get_root(doc) : nullptr;
        size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        if (root && yyjson_is_arr(root)) {
            yyjson_arr_foreach(root, idx, max, item) {
                if (start + idx >= end) break;
                yyjson_val* filesObj = yyjson_is_arr(item) ? yyjson_arr_get_first(item) : nullptr;
                if (!filesObj || !yyjson_is_obj(filesObj)) continue; // removed or private mod

                api::mod::ModDetail current;
                current.providerKey = providerKey();
                size_t fIdx = 0, fMax = 0;
                yyjson_val* fKey = nullptr;
                yyjson_val* fVal = nullptr;
                yyjson_obj_foreach(filesObj, fIdx, fMax, fKey, fVal) {
                    api::mod::StoreFileInfo info;
                    info.checksum = jsonStr(fVal, "_sMd5Checksum");
                    yyjson_val* archivedVal = yyjson_obj_get(fVal, "_bIsArchived");
                    info.isArchived = archivedVal && yyjson_get_bool(archivedVal);
                    current.files.push_back(std::move(info));
                }
                const auto& [modId, fingerprint] = installed[start + idx];
                if (api::mod::isOutdated(current, fingerprint)) result.updatedModIds.push_back(modId);
            }
        }
        if (doc) yyjson_doc_free(doc);
    }

    appLog::info("GameBanana", "Update check: " + std::to_string(result.updatedModIds.size()) + " of " + std::to_string(installed.size()) + " mod(s) outdated");
    result.success = true;
    return result;
}

void GameBananaProvider::refreshCatalog() {
    TidMapCache::instance().invalidateRemote();
    std::lock_guard lock(m_cacheMutex);
    m_gameImageUrlCache.clear();
    m_detectedMixedPcGames.clear();
    m_categoryCache.clear();
    m_modListCache.clear();
    m_fileInspectCache.clear();
    appLog::info("GameBanana", "Cleared cached mod pages, categories, file inspections, and image URLs for refresh");
}
