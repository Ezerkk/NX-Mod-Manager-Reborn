/**
 * saltyNx - detection of the SaltyNX sysmodule (GPL-2.0)
 */

#include "utils/saltyNx.hpp"
#include "utils/fsHelper.hpp"

#include <algorithm>
#include <cctype>
#include <dirent.h>
#include <vector>

namespace saltyNx {

namespace {

constexpr const char* kSysmoduleDir = "/atmosphere/contents/0000000000534C56";
constexpr const char* kExceptionsPath = "/SaltySD/exceptions.txt";
constexpr const char* kPluginsDir = "/SaltySD/plugins";

std::string upperCopy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

/** @brief Non-empty, non-comment lines of exceptions.txt, trimmed and upper-cased */
std::vector<std::string> readExceptions() {
    std::vector<std::string> lines;
    auto bytes = fs::readFile(kExceptionsPath);
    std::string cur;
    auto flush = [&] {
        size_t b = cur.find_first_not_of(" \t\r");
        size_t e = cur.find_last_not_of(" \t\r");
        if (b != std::string::npos) {
            std::string t = cur.substr(b, e - b + 1);
            if (t[0] != ';' && t[0] != '#' && t.rfind("//", 0) != 0) lines.push_back(upperCopy(t));
        }
        cur.clear();
    };
    for (uint8_t ch : bytes) {
        if (ch == '\n') flush();
        else cur.push_back(static_cast<char>(ch));
    }
    flush();
    return lines;
}

/** @brief Raw lines of exceptions.txt without their line terminators (SaltyNX matches from the first column) */
std::vector<std::string> readRawLines(bool* crlf) {
    std::vector<std::string> lines;
    auto bytes = fs::readFile(kExceptionsPath);
    std::string text(bytes.begin(), bytes.end());
    if (crlf) *crlf = text.find("\r\n") != std::string::npos;
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        std::string line = text.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return lines;
}

bool startsWithNoCase(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(s[i])) != std::toupper(static_cast<unsigned char>(prefix[i]))) return false;
    }
    return true;
}

bool writeLines(const std::vector<std::string>& lines, bool crlf) {
    if (!fs::ensureDir("/SaltySD")) return false;
    std::string text;
    for (const auto& l : lines) {
        text += l;
        text += crlf ? "\r\n" : "\n";
    }
    return fs::writeFile(kExceptionsPath, text.data(), text.size()) == 0;
}

bool romfsModInstalled(const std::string& tid) {
    std::string romfs = "/atmosphere/contents/" + upperCopy(tid) + "/romfs";
    DIR* dir = opendir(romfs.c_str());
    if (!dir) return false;
    bool any = false;
    while (struct dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '.' && (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0'))) continue;
        any = true;
        break;
    }
    closedir(dir);
    return any;
}

} // namespace

bool isInstalled() {
    return fs::fileExists(std::string(kSysmoduleDir) + "/exefs.nsp");
}

bool isActive() {
    return isInstalled() && fs::fileExists(std::string(kSysmoduleDir) + "/flags/boot2.flag");
}

bool isExcluded(const std::string& tid) {
    std::string x = "X" + upperCopy(tid);
    std::string r = "R" + upperCopy(tid);
    bool hasRomfs = false, romfsChecked = false;
    for (const auto& line : readRawLines(nullptr)) {
        if (startsWithNoCase(line, x)) return true;
        if (startsWithNoCase(line, r)) {
            if (!romfsChecked) {
                hasRomfs = romfsModInstalled(tid);
                romfsChecked = true;
            }
            if (hasRomfs) return true;
        }
    }
    return false;
}

bool injectsInto(const std::string& tid) {
    return isActive() && !isExcluded(tid);
}

bool addExclusion(const std::string& tid) {
    std::string x = "X" + upperCopy(tid);
    bool crlf = false;
    auto lines = readRawLines(&crlf);
    if (std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return startsWithNoCase(l, x); })) return true;
    while (!lines.empty() && lines.back().empty()) lines.pop_back(); // no blank gap before the new entry
    lines.push_back(x);
    return writeLines(lines, crlf) && isExcluded(tid);
}

bool removeExclusion(const std::string& tid) {
    std::string x = "X" + upperCopy(tid);
    bool crlf = false;
    auto lines = readRawLines(&crlf);
    size_t before = lines.size();
    lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const std::string& l) { return startsWithNoCase(l, x); }), lines.end());
    if (lines.size() == before) return true;
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    return writeLines(lines, crlf);
}

std::string diagnosticSummary() {
    std::string base(kSysmoduleDir);
    if (!fs::fileExists(base + "/exefs.nsp")) return "  not installed\n";
    std::string out = std::string("  sysmodule: installed, boot2 ") + (fs::fileExists(base + "/flags/boot2.flag") ? "ON" : "off") + "\n";

    auto lines = readExceptions();
    out += "  exceptions.txt: ";
    if (lines.empty()) out += fs::fileExists(kExceptionsPath) ? "(no entries)\n" : "(missing)\n";
    else {
        out += std::to_string(lines.size()) + " entr" + (lines.size() == 1 ? "y" : "ies") + "\n";
        size_t shown = 0;
        for (const auto& l : lines) {
            if (++shown > 40) {
                out += "    ...\n";
                break;
            }
            out += "    " + l + "\n";
        }
    }

    std::string plugins;
    if (DIR* dir = opendir(kPluginsDir)) {
        while (struct dirent* ent = readdir(dir)) {
            if (!ent->d_name || ent->d_name[0] == '.') continue;
            if (!plugins.empty()) plugins += ", ";
            plugins += ent->d_name;
        }
        closedir(dir);
    }
    out += "  plugins: " + (plugins.empty() ? std::string("(none)") : plugins) + "\n";
    return out;
}

} // namespace saltyNx
