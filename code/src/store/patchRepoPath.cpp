/**
 * patchRepoPath - Turns a file path of a community patch repository into game / mod / version (GPL-2.0)
 */

#include "store/patchRepoPath.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains(const std::string& text, const char* needle) { return text.find(needle) != std::string::npos; }

/** @brief Trim spaces and leftover separators, and collapse inner spaces */
std::string tidy(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '_') c = ' ';
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out.push_back(c);
    }
    auto junk = [](char c) { return c == ' ' || c == '-' || c == '.'; };
    while (!out.empty() && junk(out.back())) out.pop_back();
    size_t start = 0;
    while (start < out.size() && junk(out[start])) start++;
    return out.substr(start);
}

std::string alnumKey(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c >= 0x80) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

/** @brief "1.0.6", "v1.12", "1.0.5A", "1.0.3-bk1" -> version without "v"; empty when the text is anything else */
std::string pureVersion(const std::string& s) {
    size_t i = (!s.empty() && (s[0] == 'v' || s[0] == 'V')) ? 1 : 0;
    size_t start = i;
    int dots = 0;
    if (i >= s.size() || !isDigit(s[i])) return "";
    while (i < s.size() && (isDigit(s[i]) || (s[i] == '.' && i + 1 < s.size() && isDigit(s[i + 1])))) {
        if (s[i] == '.') dots++;
        i++;
    }
    if (dots == 0) return "";
    if (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) i++;
    if (i < s.size() && s[i] == '-') {
        i++;
        while (i < s.size() && std::isalnum(static_cast<unsigned char>(s[i]))) i++;
    }
    return i == s.size() ? s.substr(start) : "";
}

/** @brief Find the first version inside a text ("DS_STB_v.1.12_60fps", "CCR v104 60fps"); begin/end cover its "v" too */
std::string findVersion(const std::string& s, size_t& begin, size_t& end) {
    for (size_t i = 0; i < s.size(); ++i) {
        if (!isDigit(s[i]) || (i > 0 && (isDigit(s[i - 1]) || (s[i - 1] == '.' && i > 1 && isDigit(s[i - 2]))))) continue;
        size_t j = i;
        int dots = 0;
        while (j < s.size() && (isDigit(s[j]) || (s[j] == '.' && j + 1 < s.size() && isDigit(s[j + 1])))) {
            if (s[j] == '.') dots++;
            j++;
        }
        size_t v = i;
        if (v > 0 && s[v - 1] == '.') v--;
        bool hasV = v > 0 && (s[v - 1] == 'v' || s[v - 1] == 'V') &&
                    (v == 1 || !std::isalpha(static_cast<unsigned char>(s[v - 2])));
        if (hasV) v--;
        else v = i;

        if (dots > 0 && (hasV || i == 0 || !std::isalpha(static_cast<unsigned char>(s[i - 1])))) {
            begin = v;
            end = j;
            return s.substr(i, j - i);
        }
        if (hasV && dots == 0 && j - i == 3) { // "v104" is how the author writes 1.0.4
            begin = v;
            end = j;
            return std::string{s[i], '.', s[i + 1], '.', s[i + 2]};
        }
        i = j;
    }
    return "";
}

std::string removeVersion(const std::string& s) {
    size_t begin = 0, end = 0;
    if (findVersion(s, begin, end).empty()) return tidy(s);
    return tidy(s.substr(0, begin) + " " + s.substr(end));
}

/** @brief Locate a Title ID in "0100...", "[0100...]" or "Asia [0100...]"; label receives the text before it */
std::string findTid(const std::string& seg, std::string& label) {
    size_t run = 0;
    for (size_t i = 0; i <= seg.size(); ++i) {
        if (i < seg.size() && std::isxdigit(static_cast<unsigned char>(seg[i]))) {
            run++;
            continue;
        }
        if (run == 16 && seg.compare(i - 16, 2, "01") == 0) {
            std::string tid = seg.substr(i - 16, 16);
            for (char& c : tid) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            // "Baten Kaitos I & II" and "Sonic x Shadow" use the ID of a sub-program: the installed title is the base one
            tid.replace(13, 3, "000");
            label = seg.substr(0, i - 16);
            label.erase(std::remove(label.begin(), label.end(), '['), label.end());
            label = tidy(label);
            return tid;
        }
        run = 0;
    }
    return "";
}

/** @brief Folders filed under the Title ID of another game in the source repository (checked by Build ID / cheat DB) */
void fixKnownMistakes(PatchRepoPath& p) {
    if (p.tid == "010065301A2E0000" && p.gameName.rfind("Xenoblade", 0) == 0) p.tid = "0100FF500E34A000";
    else if (p.tid == "01005C7015D30000" && p.gameName == "CRYMACHINA") p.tid = "010055B01AA08000";
}

} // namespace

PatchRepoPath parsePatchRepoPath(const std::string& relPath) {
    PatchRepoPath p;

    std::vector<std::string> segs;
    size_t pos = 0;
    while (true) {
        size_t slash = relPath.find('/', pos);
        segs.push_back(relPath.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos));
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    if (segs.size() < 3) return p;

    const std::string file = segs.back();
    const size_t dot = file.rfind('.');
    if (dot == std::string::npos || dot == 0) return p;
    const std::string ext = lower(file.substr(dot + 1));
    const bool isIps = ext == "ips";
    const bool isArchive = ext == "zip" || ext == "7z" || ext == "rar";
    if (!isIps && !isArchive && ext != "pchtxt") return p;
    const std::string stem = file.substr(0, dot);

    // Emulator-only tools, their translations, and packs the author himself marks as outdated
    const std::string lowPath = lower(relPath);
    for (const char* skip : {"ultracam", "optimizer", "don't use it"}) {
        if (contains(lowPath, skip)) return p;
    }

    p.gameName = tidy(segs[0]);
    size_t the = p.gameName.find(", The"); // "Legend of Zelda, The - ..." -> "The Legend of Zelda - ..."
    if (the != std::string::npos) p.gameName = "The " + p.gameName.substr(0, the) + p.gameName.substr(the + 5);
    std::string label;
    p.tid = findTid(segs[1], label);
    size_t first = 2;
    if (p.tid.empty()) {
        // The only game without a Title ID folder
        const std::string low = lower(stem);
        if (contains(low, "brilliantdiamond")) {
            p.tid = "0100000011D90000";
            p.gameName = "Pokemon Brilliant Diamond";
        } else if (contains(low, "shiningpearl")) {
            p.tid = "010018E011D92000";
            p.gameName = "Pokemon Shining Pearl";
        } else {
            return p;
        }
        first = 1;
    }
    fixKnownMistakes(p);

    std::vector<std::string> parts;
    if (!label.empty()) {
        static const std::vector<std::string> kRegions = {"asia", "china", "eu", "japan", "us"};
        if (std::find(kRegions.begin(), kRegions.end(), lower(label)) != kRegions.end()) p.gameName += " (" + label + ")";
        else parts.push_back(label); // "Shadow - [TID]": one of the games of a collection
    }

    // Game version: exact file name, then a "1.0.1" folder, then whatever the archive name mentions
    p.gameVersion = pureVersion(stem);
    const bool stemIsVersion = !p.gameVersion.empty();
    if (!stemIsVersion) {
        for (size_t i = first; i + 1 < segs.size(); ++i) {
            std::string v = pureVersion(segs[i]);
            if (std::count(v.begin(), v.end(), '.') >= 2) p.gameVersion = v;
        }
    }
    if (p.gameVersion.empty()) {
        size_t b = 0, e = 0;
        p.gameVersion = findVersion(stem, b, e);
    }

    auto addPart = [&parts](const std::string& text) {
        std::string key = alnumKey(text);
        if (key.empty()) return;
        if (!parts.empty()) {
            std::string last = alnumKey(parts.back());
            if (contains(last, key.c_str())) return;        // "Uncap FPS" / "Uncap"
        }
        parts.push_back(text);
    };

    for (size_t i = first; i + 1 < segs.size(); ++i) {
        std::string seg = segs[i];
        std::string low = lower(seg);
        if (contains(low, "for switch") || contains(low, "switch files") || contains(low, "hardware only") || low == "ips mods" ||
            contains(low, "fps ips")) {
            p.switchBuild = true;
            seg = tidy(seg.substr(0, seg.find('(')));
            low = lower(seg);
            // "60fps IPS File" names the mod; "IPS Files", "IPS Format", "Switch Files" only name the format
            size_t ips = low.find("ips");
            seg = tidy(ips == std::string::npos ? "" : seg.substr(0, ips));
        } else {
            if (low == "exefs" || low == "mods" || low == "zip folder" || low == "fps") continue;
            if (pureVersion(seg) == p.gameVersion && !p.gameVersion.empty()) continue;
            size_t note = low.find("(use this");
            if (note != std::string::npos) seg = seg.substr(0, note);
            if (seg.size() > 2 && seg.front() == '[' && seg.back() == ']') seg = seg.substr(1, seg.size() - 2);
            size_t b = 0, e = 0;
            if (findVersion(seg, b, e) == p.gameVersion && !p.gameVersion.empty()) {
                if (b == 0) continue; // "1.1.0 - <note from the author>"
                seg = seg.substr(0, b) + " " + seg.substr(e);
            }
            seg = tidy(seg);
        }
        addPart(seg);
    }

    if (!stemIsVersion && !isIps) {
        std::string name = stem;
        if (name.size() > 2 && name.front() == '[' && name.back() == ']') name = name.substr(1, name.size() - 2);
        name = removeVersion(name.substr(0, name.find("[0"))); // drop a trailing "[<TID>][mods]"
        if (alnumKey(name) == alnumKey(p.gameName)) name = "Mod Pack";
        const std::string key = alnumKey(name);
        // "Kakarot60fps" inside "60fps" adds nothing; "60FPS (Potato Version)" does
        if (!parts.empty() && contains(key, alnumKey(parts.back()).c_str())) {
            if (parts.back() == label || contains(name, "(") || contains(name, " - ")) parts.back() = name;
        } else {
            addPart(name);
        }
    }

    for (const auto& part : parts) p.modName += (p.modName.empty() ? "" : " - ") + part;
    if (p.modName.empty()) p.modName = tidy(stem);
    p.valid = true;
    return p;
}

bool patchVersionDiffers(const std::string& patchVersion, const std::string& gameVersion) {
    auto key = [](const std::string& text) {
        std::string digits;
        for (char ch : pureVersion(text)) {
            if (isDigit(ch)) digits.push_back(ch);
            else if (ch != '.') break; // "1.0.5A", "1.0.3-bk1"
        }
        while (!digits.empty() && digits.back() == '0') digits.pop_back();
        return digits;
    };
    std::string patch = key(patchVersion);
    std::string game = key(gameVersion);
    return !patch.empty() && !game.empty() && patch != game;
}

std::string patchVersionsWithoutGame(const std::vector<std::string>& paths, const std::string& gameVersion) {
    std::vector<std::string> versions;
    for (const auto& path : paths) {
        if (path.size() < 7 || lower(path.substr(path.size() - 7)) != ".pchtxt") continue;
        size_t slash = path.rfind('/');
        size_t begin = slash == std::string::npos ? 0 : slash + 1;
        std::string version = pureVersion(path.substr(begin, path.size() - 7 - begin));
        // A patch without a version in its name, or for the installed one, may well work
        if (version.empty() || !patchVersionDiffers(version, gameVersion)) return "";
        if (std::find(versions.begin(), versions.end(), version) == versions.end()) versions.push_back(version);
    }
    std::sort(versions.begin(), versions.end());
    std::string out;
    for (const auto& version : versions) out += (out.empty() ? "" : ", ") + version;
    return out;
}
