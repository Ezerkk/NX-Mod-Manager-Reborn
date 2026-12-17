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
#include "utils/saltyNx.hpp"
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

struct ModLayoutInfo {
    std::set<std::string> exefsNames; // lower-case file names directly under an exefs/ folder
    bool hasMergeData = false;        // a "merge" folder holding *.add / manifest.byml (runtime table merger data)
};

void inspectRelPath(const std::string& relPath, ModLayoutInfo& info) {
    std::string low = lowerCopy(relPath);
    std::replace(low.begin(), low.end(), '\\', '/');
    size_t lastSlash = low.rfind('/');
    if (lastSlash == std::string::npos || lastSlash + 1 >= low.size()) return;
    size_t parentStart = low.rfind('/', lastSlash - 1);
    parentStart = (parentStart == std::string::npos) ? 0 : parentStart + 1;
    std::string parent = low.substr(parentStart, lastSlash - parentStart);
    std::string name = low.substr(lastSlash + 1);
    if (parent == "exefs") info.exefsNames.insert(name);
    if (!info.hasMergeData && low.find("/merge/") != std::string::npos &&
        ((name.size() > 4 && name.compare(name.size() - 4, 4, ".add") == 0) || name == "manifest.byml")) {
        info.hasMergeData = true;
    }
}

/** @brief Lists what matters about a mod's layout (zip or folder) without installing it */
ModLayoutInfo inspectModLayout(const ModInfo& mod) {
    ModLayoutInfo info;
    if (mod.isZip) {
        std::string zipPath = utils::getZipModFilePath(mod.path);
        if (zipPath.empty()) return info;
        ZipReader zip(zipPath);
        if (!zip.isOpen()) return info;
        for (const auto& entry : zip.files()) inspectRelPath(entry.path, info);
        return info;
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
                if (e.isFile) inspectRelPath(full, info);
                else if (cur.depth < 10) stack.push_back({full, cur.depth + 1});
            }
        }
    }
    return info;
}

/**
 * @brief Code mods (exlaunch/skyline subsdkN) from different mods all load at once. Two of them hooking the same
 *        game code is a classic cause of "the game does not start anymore", and bundles (e.g. an all-in-one pack
 *        that already contains another mod) make it likely. Report the other code modules present on the SD.
 */
std::string detectOtherCodeMods(const ModLayoutInfo& layout, const GameInfo& game, const std::vector<ModInfo>& allMods) {
    const std::set<std::string>& own = layout.exefsNames;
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
    if (!result.success && result.coreTableConflictCount > 0) {
        result.hasRuntimeMergeData = inspectModLayout(mod).hasMergeData;
    }
    if (result.success && modGameType == ModGameType::Normal && game.appId != 0) {
        result.codeModWarning = detectOtherCodeMods(inspectModLayout(mod), game, allMods);
        if (!result.codeModWarning.empty()) {
            appLog::warn("Installer", "'" + mod.displayName + "' adds a code module while other code mods are active: " + result.codeModWarning);
        }
        auto layout = inspectModLayout(mod);
        bool addsCodeModule = std::any_of(layout.exefsNames.begin(), layout.exefsNames.end(), [](const std::string& n) {
            return n.rfind("subsdk", 0) == 0 || n == "main.npdm";
        });
        std::string tid = format::appIdHex(game.appId);
        if (addsCodeModule && saltyNx::injectsInto(tid)) {
            result.saltyNxRisk = true;
            appLog::warn("Installer", "'" + mod.displayName + "' adds a code module and SaltyNX injects into " + tid +
                                          " (no X" + tid + " line in /SaltySD/exceptions.txt)");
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
