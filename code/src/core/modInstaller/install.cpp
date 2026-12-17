/**
 * ModInstaller - 公共 API 分发
 */

#include "core/modInstaller/install.hpp"
#include "core/modInstaller/installZip.hpp"
#include "core/modInstaller/installDir.hpp"
#include "core/modInstaller/utils.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/zipReader.hpp"
#include <algorithm>
#include <cctype>
#include <set>

namespace ModInstaller {

namespace {

std::string lowerCopy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/** @brief Adds the file name when the path's parent folder is "exefs" (code module, main.npdm, ...) */
void addIfExefsFile(const std::string& relPath, std::set<std::string>& out) {
    std::string low = lowerCopy(relPath);
    std::replace(low.begin(), low.end(), '\\', '/');
    size_t lastSlash = low.rfind('/');
    if (lastSlash == std::string::npos || lastSlash + 1 >= low.size()) return;
    size_t parentStart = low.rfind('/', lastSlash - 1);
    parentStart = (parentStart == std::string::npos) ? 0 : parentStart + 1;
    if (low.compare(parentStart, lastSlash - parentStart, "exefs") != 0) return;
    out.insert(low.substr(lastSlash + 1));
}

/** @brief Lists the exefs/ file names (lower-case) shipped by a mod, zip or folder */
std::set<std::string> collectModExefsNames(const ModInfo& mod) {
    std::set<std::string> names;
    if (mod.isZip) {
        std::string zipPath = utils::getZipModFilePath(mod.path);
        if (zipPath.empty()) return names;
        ZipReader zip(zipPath);
        if (!zip.isOpen()) return names;
        for (const auto& entry : zip.files()) addIfExefsFile(entry.path, names);
        return names;
    }

    struct Pending { std::string path; int depth; };
    std::vector<Pending> stack{{mod.path, 0}};
    while (!stack.empty()) {
        Pending cur = std::move(stack.back());
        stack.pop_back();
        fs::DirReader reader;
        if (reader.open(cur.path) != 0) continue;
        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& e : batch) {
                if (e.name.empty() || e.name[0] == '.') continue;
                std::string full = cur.path + "/" + e.name;
                if (e.isFile) addIfExefsFile(full, names);
                else if (cur.depth < 8) stack.push_back({full, cur.depth + 1});
            }
        }
    }
    return names;
}

/**
 * @brief Code mods (exlaunch/skyline subsdkN) from different mods all load at once. Two of them hooking the same
 *        game code is a classic cause of "the game does not start anymore", and bundles (e.g. an all-in-one pack
 *        that already contains another mod) make it likely. Report the other code modules present on the SD.
 */
std::string detectOtherCodeMods(const ModInfo& mod, const GameInfo& game, const std::vector<ModInfo>& allMods) {
    std::set<std::string> own = collectModExefsNames(mod);
    bool shipsCode = std::any_of(own.begin(), own.end(), [](const std::string& n) { return n.rfind("subsdk", 0) == 0; });
    if (!shipsCode) return {};

    std::string exefsDir = contentsPath + "/" + format::appIdHex(game.appId) + "/exefs";
    std::vector<fs::DirEntry> entries = fs::listItems(exefsDir);
    std::string warning;
    std::vector<char> crcBuf(64 * 1024);
    for (const auto& e : entries) {
        if (!e.isFile) continue;
        std::string low = lowerCopy(e.name);
        if (low.rfind("subsdk", 0) != 0 || own.count(low)) continue;
        std::string owner = utils::findConflictModName(exefsDir + "/" + e.name, 0, allMods, crcBuf.data(), crcBuf.size(), nullptr);
        if (!warning.empty()) warning += ", ";
        warning += e.name + (owner.empty() ? "" : " (" + owner + ")");
    }
    return warning;
}

} // namespace

InstallResult install(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, const std::vector<ModInfo>& allMods, std::function<void(const Progress&)> progressCb, std::stop_token token, ConflictPolicy policy) {

    InstallResult result = mod.isZip ? installFromZip(mod, game, modGameType, allMods, progressCb, token, policy)
                                     : installFromDir(mod, game, modGameType, allMods, progressCb, token, policy);
    if (result.success && modGameType == ModGameType::Normal && game.appId != 0) {
        result.codeModWarning = detectOtherCodeMods(mod, game, allMods);
        if (!result.codeModWarning.empty()) {
            appLog::warn("Installer", "'" + mod.displayName + "' adds a code module while other code mods are active: " + result.codeModWarning);
        }
    }
    return result;
}

UninstallResult uninstall(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, std::function<void(const Progress&)> progressCb) {

    UninstallResult result = mod.isZip ? uninstallZip(mod, game, modGameType, progressCb)
                                       : uninstallDir(mod, game, modGameType, progressCb);
    if (result.success) appLog::info("Installer", "Uninstalled mod '" + mod.displayName + "'");
    else appLog::warn("Installer", "Uninstall failed for '" + mod.displayName + "': " + result.errorMsg + " " + result.errorFile);
    return result;
}

} // namespace ModInstaller
