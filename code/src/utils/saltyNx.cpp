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

} // namespace

bool isActive() {
    std::string base(kSysmoduleDir);
    return fs::fileExists(base + "/exefs.nsp") && fs::fileExists(base + "/flags/boot2.flag");
}

bool injectsInto(const std::string& tid) {
    if (!isActive()) return false;
    std::string blocked = "X" + upperCopy(tid);
    auto lines = readExceptions();
    return std::none_of(lines.begin(), lines.end(), [&](const std::string& l) { return l.rfind(blocked, 0) == 0; });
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
