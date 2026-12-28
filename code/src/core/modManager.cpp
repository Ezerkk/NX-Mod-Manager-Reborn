/**
 * ModManager - Mod 数据管理
 */

#include "core/modManager.hpp"
#include "core/modInstaller/conflictBackup.hpp"
#include "core/modInstaller/utils.hpp"
#include "utils/fsHelper.hpp"
#include "utils/format.hpp"
#include "utils/strSort.hpp"
#include "utils/textClean.hpp"
#include "common/config.hpp"
#include <borealis/core/i18n.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>

namespace {

// 多个模组可能指向同一个 Title ID 或补丁集。去重后每个物理目标只操作一次，
// 避免重复重命名导致失败。
void appendUniqueTarget(std::vector<ModInstaller::targets::ManagedTarget>& targets, const ModInstaller::targets::ManagedTarget& target) {
    auto it = std::find_if(targets.begin(), targets.end(), [&](const auto& current) {
        return current.kind == target.kind && current.path == target.path;
    });
    if (it == targets.end()) targets.push_back(target);
}

// IPS 补丁通过后缀改名实现禁用；目录保留，便于同一补丁集整体恢复。
bool disableIpsFiles(const std::string& ipsDir) {
    if (!fs::dirExists(ipsDir)) return true;
    auto files = fs::listSubFiles(ipsDir, {".ips"});
    for (const auto& fileName : files) {
        if (!fs::moveFile(ipsDir + "/" + fileName, ipsDir + "/" + fileName + "-disable")) return false;
    }
    return true;
}

// 仅恢复 .ips-disable 文件，补丁目录中的其他文件保持不变。
bool enableIpsFiles(const std::string& ipsDir) {
    if (!fs::dirExists(ipsDir)) return true;
    auto files = fs::listSubFiles(ipsDir, {".ips-disable"});
    for (const auto& fileName : files) {
        std::string restored = fileName.substr(0, fileName.size() - 8);
        if (!fs::moveFile(ipsDir + "/" + fileName, ipsDir + "/" + restored)) return false;
    }
    return true;
}

// ARCropolis disables mod directories by prefixing the folder name with '.'
std::string arcropolisDisabledPath(const std::string& path) {
    size_t slash = path.rfind('/');
    if (slash == std::string::npos) return "." + path;
    return path.substr(0, slash + 1) + "." + path.substr(slash + 1);
}

// Entries saved before v1.2.6 have no provider: recognise the source from the link stored with the mod.
// Returns empty when it cannot be told (a wrong guess would open some unrelated mod's store page).
std::string inferProviderKey(const std::string& authorLink) {
    if (authorLink.find("gamebanana.com") != std::string::npos) return "gamebanana";
    if (authorLink.find("github.com/cucholix/") != std::string::npos) return "github_cucholix";
    if (authorLink.find("github.com/theboy181/") != std::string::npos) return "github_theboy181";
    if (authorLink.find("switch-cheats-db") != std::string::npos || authorLink.find("nx-cheats-db") != std::string::npos) return "github_cheats";
    return "";
}

void writeStoreModJson(JsonFile& json, const ModInfo& info) {
    json.setString(info.dirName, "displayName", info.displayName);
    json.setString(info.dirName, "type", info.type);
    json.setString(info.dirName, "description", info.description);
    json.setString(info.dirName, "modVersion", info.modVersion);
    json.setString(info.dirName, "gameVersion", info.gameVersion);
    json.setString(info.dirName, "author", info.author);
    json.setString(info.dirName, "authorLink", info.authorLink);
    json.setString(info.dirName, "size", info.size);
    json.setString(info.dirName, "modID", std::to_string(info.modID));
    json.setString(info.dirName, "fileCrc32", info.fileCrc32);
    json.setString(info.dirName, "providerKey", info.providerKey);
    json.setString(info.dirName, "externalId", info.externalId);
}

} // namespace

std::vector<ModInstaller::targets::ManagedTarget> ModManager::collectAllManagedTargets() {
    std::vector<ModInstaller::targets::ManagedTarget> result;
    std::string gameTid = format::appIdHex(m_game.appId);
    // 当前游戏的 contents/<TitleID> 始终加入保底目标，保持原有无模组时的行为；
    // 具体补丁目标只从已安装模组收集，避免误操作未安装模组。
    result.push_back({
        ModInstaller::targets::ManagedTargetKind::ContentsDirectory,
        ModInstaller::contentsPath + "/" + gameTid
    });

    for (const auto& mod : m_mods) {
        if (!mod.isInstalled) continue;
        auto targets = ModInstaller::utils::collectManagedTargets(mod, m_game);
        for (const auto& target : targets) appendUniqueTarget(result, target);
    }
    return result;
}

ModManager::ModManager(const GameInfo& game)
    : m_game(game), m_modGameType(modGameType::detect(game.appId))
{
    m_modJson.load(game.dirPath + config::modInfoFile);

    // 扫描 mod 子目录
    auto dirs = fs::listSubDirs(game.dirPath);
    bool hasInstalledMod = false;

    for (const auto& dirName : dirs) {
        ModInfo info;

        // 显示名回滚：displayName → 目录名
        std::string displayName = m_modJson.getString(dirName, "displayName");
        info.displayName = displayName.empty() ? dirName : displayName;

        // 元数据
        info.type        = m_modJson.getString(dirName, "type", "other");
        info.description = m_modJson.getString(dirName, "description");
        info.modVersion  = m_modJson.getString(dirName, "modVersion");
        info.author      = m_modJson.getString(dirName, "author");
        info.authorLink  = m_modJson.getString(dirName, "authorLink");
        info.size        = m_modJson.getString(dirName, "size");
        info.isInstalled = m_modJson.getBool(dirName, "installed", false);
        {
            std::string modIdStr = m_modJson.getString(dirName, "modID", "-1");
            char* endPtr = nullptr;
            long parsedId = std::strtol(modIdStr.c_str(), &endPtr, 10);
            info.modID = (endPtr && endPtr != modIdStr.c_str()) ? static_cast<int>(parsedId) : -1;
        }
        info.fileCrc32   = m_modJson.getString(dirName, "fileCrc32");
        info.externalId  = m_modJson.getString(dirName, "externalId");
        info.providerKey = m_modJson.getString(dirName, "providerKey");
        if (info.providerKey.empty() && info.modID > 0) info.providerKey = inferProviderKey(info.authorLink);
        info.dirName     = dirName;
        info.gameVersion = m_modJson.getString(dirName, "gameVersion");
        if (info.isInstalled) hasInstalledMod = true;

        std::string modDir = game.dirPath + "/" + dirName;
        info.isZip = !fs::listSubFiles(modDir, config::modFileExts).empty();
        info.path  = modDir;
        info.isPending         = true;
        info.isMetadataPending = info.size.empty() || (info.modID > 0 && info.fileCrc32.empty());

        m_mods.push_back(std::move(info));
    }

    if (!hasInstalledMod) buildUnmanagedModPlan();

    // 三级排序：已安装 > 未安装 → 类型分组 → 拼音
    strSort::sortAZ(m_mods, &ModInfo::displayName, &ModInfo::isInstalled, &ModInfo::type);
}

void ModManager::buildUnmanagedModPlan() {
    auto contentDirs = fs::listSubDirs(ModInstaller::contentsPath);
    for (const auto& dirName : contentDirs) {
        if (!format::isMainOrDlcTid(m_game.appId, dirName)) continue;

        std::string tidPath = ModInstaller::contentsPath + "/" + dirName;
        auto entries = fs::listItems(tidPath);
        auto cheatFiles = fs::listSubFiles(tidPath + "/cheats", {".txt"});
        bool hasCheatContent = !cheatFiles.empty();
        bool hasOtherContent = false;

        for (const auto& entry : entries) {
            if (entry.isFile) {
                if (entry.name == "romfs_metadata.bin") continue;

                hasOtherContent = true;
                break;
            }

            if (entry.name == "cheats") continue;
            if (!fs::containsFileRecursive(tidPath + "/" + entry.name, {"romfs_metadata.bin"})) continue;

            hasOtherContent = true;
            break;
        }

        if (hasCheatContent) m_unmanagedCheatTids.push_back(dirName);
        if (hasOtherContent) m_unmanagedOtherTids.push_back(dirName);
    }
}

ModManager::UnmanagedModExtractResult ModManager::extractUnmanagedMods() {
    UnmanagedModExtractResult result;
    const std::string cheatBaseName = "LocalExtract-Cheats";
    const std::string otherBaseName = "LocalExtract-OtherFiles";

    std::string cheatModPath;
    std::string cheatContentsPath;
    std::string otherModPath;
    std::string otherContentsPath;

    struct MoveRecord {
        std::string source;
        std::string target;
    };
    std::vector<MoveRecord> movedDirs;

    auto cleanupCreatedMods = [&] {
        if (!cheatModPath.empty()) fs::removeDirAll(cheatModPath);
        if (!otherModPath.empty()) fs::removeDirAll(otherModPath);
    };

    auto rollbackMovedDirs = [&] {
        bool rollbackFailed = false;
        for (auto it = movedDirs.rbegin(); it != movedDirs.rend(); ++it) {
            if (!fs::moveDir(it->target, it->source)) rollbackFailed = true;
        }
        if (!rollbackFailed) cleanupCreatedMods();
        return rollbackFailed;
    };

    auto moveFailed = [&](const std::string& path) {
        result.errorPath = path;
        result.rollbackFailed = rollbackMovedDirs();
        return result;
    };

    if (!m_unmanagedCheatTids.empty()) {
        cheatModPath = fs::ensureUniqueDirPath(m_game.dirPath + "/" + cheatBaseName);
        cheatContentsPath = cheatModPath + "/contents";
        if (!fs::ensureDir(cheatContentsPath)) {
            result.errorPath = cheatContentsPath;
            cleanupCreatedMods();
            return result;
        }
    }

    if (!m_unmanagedOtherTids.empty()) {
        otherModPath = fs::ensureUniqueDirPath(m_game.dirPath + "/" + otherBaseName);
        otherContentsPath = otherModPath + "/contents";
        if (!fs::ensureDir(otherContentsPath)) {
            result.errorPath = otherContentsPath;
            cleanupCreatedMods();
            return result;
        }
    }

    for (const auto& tid : m_unmanagedCheatTids) {
        std::string sourceTidPath = ModInstaller::contentsPath + "/" + tid;
        bool hasOtherContent = std::find(m_unmanagedOtherTids.begin(), m_unmanagedOtherTids.end(), tid) != m_unmanagedOtherTids.end();

        if (!hasOtherContent) {
            std::string targetTidPath = cheatContentsPath + "/" + tid;
            if (!fs::moveDir(sourceTidPath, targetTidPath)) return moveFailed(sourceTidPath);
            movedDirs.push_back({sourceTidPath, targetTidPath});
            continue;
        }

        std::string targetTidPath = cheatContentsPath + "/" + tid;
        if (!fs::ensureDir(targetTidPath)) return moveFailed(targetTidPath);

        std::string sourceCheatsPath = sourceTidPath + "/cheats";
        std::string targetCheatsPath = targetTidPath + "/cheats";
        if (!fs::moveDir(sourceCheatsPath, targetCheatsPath)) return moveFailed(sourceCheatsPath);
        movedDirs.push_back({sourceCheatsPath, targetCheatsPath});
    }

    for (const auto& tid : m_unmanagedOtherTids) {
        std::string sourceTidPath = ModInstaller::contentsPath + "/" + tid;
        std::string targetTidPath = otherContentsPath + "/" + tid;
        if (!fs::moveDir(sourceTidPath, targetTidPath)) return moveFailed(sourceTidPath);
        movedDirs.push_back({sourceTidPath, targetTidPath});
    }

    std::vector<ModInfo> extractedMods;
    extractedMods.reserve(2);

    if (!cheatModPath.empty()) {
        std::string dirName = cheatModPath.substr(cheatModPath.rfind('/') + 1);
        std::string displayName = brls::getStr("other/modManager/cheats");
        if (dirName.size() > cheatBaseName.size()) displayName += dirName.substr(cheatBaseName.size());

        ModInfo info;
        info.displayName = displayName;
        info.type = "cheat";
        info.description = brls::getStr("other/modManager/cheatsDescription");
        info.isInstalled = false;
        info.isZip = false;
        info.modID = -1;
        info.dirName = dirName;
        info.path = cheatModPath;
        info.isPending         = true;
        info.isMetadataPending = true;

        m_modJson.setString(dirName, "displayName", displayName);
        m_modJson.setString(dirName, "type", info.type);
        m_modJson.setString(dirName, "description", info.description);
        m_modJson.setBool(dirName, "installed", false);
        extractedMods.push_back(std::move(info));
    }

    if (!otherModPath.empty()) {
        std::string dirName = otherModPath.substr(otherModPath.rfind('/') + 1);
        std::string displayName = brls::getStr("other/modManager/otherFiles");
        if (dirName.size() > otherBaseName.size()) displayName += dirName.substr(otherBaseName.size());

        ModInfo info;
        info.displayName = displayName;
        info.type = "other";
        info.description = brls::getStr("other/modManager/otherDescription");
        info.isInstalled = false;
        info.isZip = false;
        info.modID = -1;
        info.dirName = dirName;
        info.path = otherModPath;
        info.isPending         = true;
        info.isMetadataPending = true;

        m_modJson.setString(dirName, "displayName", displayName);
        m_modJson.setString(dirName, "type", info.type);
        m_modJson.setString(dirName, "description", info.description);
        m_modJson.setBool(dirName, "installed", false);
        extractedMods.push_back(std::move(info));
    }

    m_modJson.save();

    for (auto& mod : extractedMods) m_mods.push_back(std::move(mod));
    m_unmanagedCheatTids.clear();
    m_unmanagedOtherTids.clear();
    result.success = true;
    return result;
}

int ModManager::transitModCount() {
    return fs::countItems(config::transitDir, config::modFileExts);
}

std::vector<fs::DirEntry> ModManager::scanTransitMods() {
    return fs::listItems(config::transitDir, config::modFileExts);
}

int ModManager::addModsFormTransit(const std::string& dirPath, const std::vector<fs::DirEntry>& selectedMods) {
    int success = 0;
    for (const auto& mod : selectedMods) {
        std::string src = std::string(config::transitDir) + "/" + mod.name;
        if (mod.isFile) {
            // zip 文件：创建子目录（去掉扩展名），把 zip 移入
            auto dotPos = mod.name.rfind('.');
            std::string modDirName = (dotPos != std::string::npos) ? mod.name.substr(0, dotPos) : mod.name;
            std::string modDir = fs::ensureUniqueDirPath(dirPath + "/" + modDirName);
            fs::ensureDir(modDir);
            std::string dst = modDir + "/" + mod.name;
            if (fs::moveFile(src, dst)) success++;
        } else {
            // 目录 mod：检测冲突后移动
            std::string dst = fs::ensureUniqueDirPath(dirPath + "/" + mod.name);
            if (fs::moveDir(src, dst)) success++;
        }
    }
    return success;
}

int ModManager::addModsFormTransitForModList(const std::vector<fs::DirEntry>& selectedMods) {
    return importModsFromDirectory(config::transitDir, selectedMods);
}

int ModManager::importModsFromDirectory(const std::string& sourceDir, const std::vector<fs::DirEntry>& selectedMods) {
    int success = 0;
    const std::string& dirPath = m_game.dirPath;
    std::string base = sourceDir;
    while (base.size() > 1 && base.back() == '/') base.pop_back();

    for (const auto& mod : selectedMods) {
        std::string src = base + "/" + mod.name;
        std::string modDir;

        if (mod.isFile) {
            auto dotPos = mod.name.rfind('.');
            std::string baseName = (dotPos != std::string::npos) ? mod.name.substr(0, dotPos) : mod.name;
            modDir = fs::ensureUniqueDirPath(dirPath + "/" + baseName);
            fs::ensureDir(modDir);
            if (!fs::moveFile(src, modDir + "/" + mod.name)) continue;
        } else {
            modDir = fs::ensureUniqueDirPath(dirPath + "/" + mod.name);
            if (!fs::moveDir(src, modDir)) continue;
        }
        success++;

        std::string dirName = modDir.substr(modDir.rfind('/') + 1);
        ModInfo info;
        info.displayName = dirName;
        info.type        = "other";
        info.isZip       = !fs::listSubFiles(modDir, config::modFileExts).empty();
        info.modID       = -1;
        info.dirName     = dirName;
        info.path        = modDir;
        info.isPending         = false;
        info.isMetadataPending = true;

        m_mods.push_back(std::move(info));
    }
    return success;
}

std::vector<ModManager::LegacyModSource> ModManager::scanLegacyModsDir(
    const std::string& gameTid,
    const std::string& displayName,
    const std::string& englishName,
    bool* outExactMatch) {
    if (outExactMatch) *outExactMatch = false;
    std::vector<LegacyModSource> allSources;
    if (!fs::dirExists(config::legacyModsRoot)) return allSources;

    auto normalizeKey = [](const std::string& s) {
        std::string ascii = textClean::sanitizeFat32Name(s, 0, true, false);
        if (ascii.empty()) ascii = s;
        std::string out;
        out.reserve(ascii.size());
        for (unsigned char c : ascii) {
            if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
        }
        return out;
    };

    std::string tidLow = normalizeKey(gameTid);
    std::string dispKey = normalizeKey(displayName);
    std::string engKey = normalizeKey(englishName);

    auto matchesGame = [&](const std::string& dirName) {
        std::string dirKey = normalizeKey(dirName);
        if (dirKey.empty()) return false;
        if (!tidLow.empty() && dirKey.find(tidLow) != std::string::npos) return true;
        if (dispKey.size() >= 4 && (dirKey == dispKey || dirKey.find(dispKey) != std::string::npos || dispKey.find(dirKey) != std::string::npos)) return true;
        if (engKey.size() >= 4 && (dirKey == engKey || dirKey.find(engKey) != std::string::npos || engKey.find(dirKey) != std::string::npos)) return true;
        return false;
    };

    std::vector<LegacyModSource> exactSources;
    auto subDirs = fs::listSubDirs(config::legacyModsRoot);
    std::sort(subDirs.begin(), subDirs.end());

    for (const auto& sub : subDirs) {
        if (sub.empty() || sub[0] == '.' || sub == "!temp_mods") continue;
        std::string fullPath = std::string(config::legacyModsRoot) + "/" + sub;
        auto rawItems = fs::listItems(fullPath, config::modFileExts);
        std::vector<fs::DirEntry> items;
        items.reserve(rawItems.size());
        for (auto& item : rawItems) {
            if (item.name.empty() || item.name[0] == '.' || item.name == "__MACOSX") continue;
            items.push_back(std::move(item));
        }
        if (items.empty()) continue;

        LegacyModSource entry{sub, std::move(fullPath), std::move(items)};
        if (matchesGame(sub)) {
            exactSources.push_back(std::move(entry));
        } else {
            allSources.push_back(std::move(entry));
        }
    }

    if (!exactSources.empty()) {
        if (outExactMatch) *outExactMatch = true;
        return exactSources;
    }
    return allSources;
}

int ModManager::installedModCount() const {
    int count = 0;
    for (const auto& m : m_mods) {
        if (m.isInstalled) count++;
    }
    return count;
}

bool ModManager::hasInstalledMod(const std::string& tidPath) {
    JsonFile json;
    json.load(tidPath + config::modInfoFile);

    for (const auto& dirName : fs::listSubDirs(tidPath)) {
        if (json.getBool(dirName, "installed", false)) {
            return true;
        }
    }
    return false;
}

std::vector<ModInfo>& ModManager::mods() {
    return m_mods;
}

const GameInfo& ModManager::game() const {
    return m_game;
}

bool ModManager::hasUnmanagedMods() const {
    return !m_unmanagedCheatTids.empty() || !m_unmanagedOtherTids.empty();
}

void ModManager::ignoreUnmanagedMods() {
    m_unmanagedCheatTids.clear();
    m_unmanagedOtherTids.clear();
}

ModGameType ModManager::modGameType() const {
    return m_modGameType;
}

void ModManager::sort() {
    sort(m_sortAsc);
}

void ModManager::toggleSortAsc() {
    m_sortAsc = !m_sortAsc;
    sort(m_sortAsc);
}

bool ModManager::sortAsc() const { 
    return m_sortAsc; 
}

void ModManager::sort(bool ascending) {
    strSort::sortAZ(m_mods, &ModInfo::displayName, &ModInfo::isInstalled, &ModInfo::type, ascending);
}

void ModManager::setDisplayName(int index, const std::string& name) {
    m_mods[index].displayName = name;
    m_modJson.setString(m_mods[index].dirName, "displayName", name);
    m_modJson.save();
}

void ModManager::deleteCustomDisplayName(int index) {
    m_mods[index].displayName = m_mods[index].dirName;
    m_modJson.removeKey(m_mods[index].dirName, "displayName");
    m_modJson.save();
}

void ModManager::setType(int index, const std::string& type) {
    m_mods[index].type = type;
    m_modJson.setString(m_mods[index].dirName, "type", type);
    m_modJson.save();
}

void ModManager::setDescription(int index, const std::string& desc) {
    m_mods[index].description = desc;
    m_modJson.setString(m_mods[index].dirName, "description", desc);
    m_modJson.save();
}

void ModManager::setModVersion(int index, const std::string& version) {
    m_mods[index].modVersion = version;
    m_modJson.setString(m_mods[index].dirName, "modVersion", version);
    m_modJson.save();
}

void ModManager::setGameVersion(int index, const std::string& version) {
    m_mods[index].gameVersion = version;
    m_modJson.setString(m_mods[index].dirName, "gameVersion", version);
    m_modJson.save();
}

void ModManager::setAuthor(int index, const std::string& author) {
    m_mods[index].author = author;
    m_modJson.setString(m_mods[index].dirName, "author", author);
    m_modJson.save();
}

void ModManager::setSize(int index, const std::string& sizeStr) {
    m_mods[index].size = sizeStr;
    m_modJson.setString(m_mods[index].dirName, "size", sizeStr);
}

void ModManager::setFileCrc32(int index, const std::string& crc32) {
    m_mods[index].fileCrc32 = crc32;
    m_modJson.setString(m_mods[index].dirName, "fileCrc32", crc32);
}

std::map<std::string, std::string> ModManager::buildUpdateCheckJson() const {
    std::map<std::string, std::string> byProvider;
    for (const auto& mod : m_mods) {
        if (mod.modID <= 0 || mod.fileCrc32.empty() || mod.providerKey.empty()) continue;
        std::string& json = byProvider[mod.providerKey];
        json += (json.empty() ? "{\"" : ",\"") + std::to_string(mod.modID) + "\":\"" + mod.fileCrc32 + "\"";
    }
    for (auto& [key, json] : byProvider) json += "}";
    return byProvider;
}

void ModManager::saveJson() {
    m_modJson.save();
}

void ModManager::addModFromStore(ModInfo info) {
    info.isPending         = false;
    info.isMetadataPending = false;

    writeStoreModJson(m_modJson, info);
    m_modJson.save();

    m_mods.push_back(std::move(info));
}

bool ModManager::updateModFromStore(int index, ModInfo info, const std::string& stagedPath, bool isZip) {
    const auto& old = m_mods[index];
    const std::string dirName = old.dirName;
    const std::string modDir = old.path;

    // Keep the current version until the new one is in place. The backup goes to the transfer folder, so even a
    // power cut halfway leaves it where "add local mod" can bring it back.
    fs::ensureDir(config::transitDir);
    const std::string backupDir = fs::ensureUniqueDirPath(std::string(config::transitDir) + dirName + "_old");
    if (!fs::moveDir(modDir, backupDir)) return false;

    bool placed = isZip ? (fs::ensureDir(modDir) && fs::moveFile(stagedPath, modDir + "/" + dirName + ".zip"))
                        : fs::moveDir(stagedPath, modDir);
    if (!placed) {
        fs::removeDirAll(modDir);
        fs::moveDir(backupDir, modDir);
        return false;
    }
    fs::removeDirAll(backupDir);

    info.dirName = dirName;
    info.path = modDir;
    info.isInstalled = false;
    info.hasUpdate = false;
    info.isZip = isZip;
    info.isPending         = false;
    info.isMetadataPending = false;

    writeStoreModJson(m_modJson, info);
    m_modJson.setBool(info.dirName, "installed", false);
    m_modJson.save();

    m_mods[index] = std::move(info);
    return true;
}

void ModManager::setPendingFocus(int modID) {
    m_pendingFocusModID = modID;
}

int ModManager::consumePendingFocus() {
    int id = m_pendingFocusModID;
    m_pendingFocusModID = -1;
    return id;
}

int ModManager::findByModID(int modID) const {
    for (int i = 0; i < static_cast<int>(m_mods.size()); i++) {
        if (m_mods[i].modID == modID) return i;
    }
    return -1;
}

bool ModManager::removeModFromModList(int idx) {
    auto& mod = m_mods[idx];

    fs::ensureDir(config::transitDir);
    std::string dest = fs::ensureUniqueDirPath(std::string(config::transitDir) + mod.dirName);
    if (!fs::moveDir(mod.path, dest)) return false;

    m_modJson.removeRootKey(mod.dirName);
    m_modJson.save();

    m_mods.erase(m_mods.begin() + idx);
    return true;
}

void ModManager::deleteModFromModList(int idx) {
    auto& mod = m_mods[idx];

    fs::removeDirAll(mod.path);

    m_modJson.removeRootKey(mod.dirName);
    m_modJson.save();

    m_mods.erase(m_mods.begin() + idx);
}

fs::RemoveResult ModManager::deleteModContents(int idx, std::function<void(int, int, const char*)> onProgress) {
    return fs::removeDirContentsWithProgress(m_mods[idx].path, std::stop_token{}, onProgress);
}

int ModManager::findByDirName(const std::string& dirName) const {
    for (int i = 0; i < static_cast<int>(m_mods.size()); i++) {
        if (m_mods[i].dirName == dirName) return i;
    }
    return -1;
}

ModInstaller::InstallResult ModManager::installMod(int index, std::function<void(const ModInstaller::Progress&)> progressCb, std::stop_token token, ModInstaller::ConflictPolicy policy) {

    return ModInstaller::install(m_mods[index], m_game, m_modGameType, m_mods, progressCb, token, policy);
}

ModInstaller::UninstallResult ModManager::uninstallMod(int index, std::function<void(const ModInstaller::Progress&)> progressCb) {

    return ModInstaller::uninstall(m_mods[index], m_game, m_modGameType, progressCb);
}

void ModManager::setInstalled(int index, bool installed) {
    m_mods[index].isInstalled = installed;
    m_modJson.setBool(m_mods[index].dirName, "installed", installed);
    m_modJson.save();
}

void ModManager::clearAllInstalledStates() {
    for (auto& mod : m_mods) {
        mod.isInstalled = false;
        m_modJson.setBool(mod.dirName, "installed", false);
    }
    m_modJson.save();
}

bool ModManager::disableMods() {
    std::string gameDirName = format::gameDirName(m_game.dirPath);
    auto targets = collectAllManagedTargets();

    for (const auto& target : targets) {
        // contents 通过目录整体改名，ARCropolis 通过目录前加 "."，IPS 目标通过文件后缀改名。
        if (target.kind == ModInstaller::targets::ManagedTargetKind::ContentsDirectory) {
            if (fs::dirExists(target.path) && !fs::moveDir(target.path, target.path + "-disable")) return false;
            continue;
        }
        if (target.kind == ModInstaller::targets::ManagedTargetKind::ArcropolisDirectory) {
            if (fs::dirExists(target.path) && !fs::moveDir(target.path, arcropolisDisabledPath(target.path))) return false;
            continue;
        }
        if (!disableIpsFiles(target.path)) return false;
    }

    // pchtxt 生成的 ips 目录
    for (const auto& mod : m_mods) {
        std::string ipsDir = ModInstaller::atmospherePath + "/exefs_patches/" + mod.dirName + "_" + gameDirName;
        if (!disableIpsFiles(ipsDir)) return false;
    }

    return true;
}

bool ModManager::enableMods() {
    std::string gameDirName = format::gameDirName(m_game.dirPath);
    auto targets = collectAllManagedTargets();

    for (const auto& target : targets) {
        if (target.kind == ModInstaller::targets::ManagedTargetKind::ContentsDirectory) {
            if (fs::dirExists(target.path + "-disable") && !fs::moveDir(target.path + "-disable", target.path)) return false;
            continue;
        }
        if (target.kind == ModInstaller::targets::ManagedTargetKind::ArcropolisDirectory) {
            std::string disabled = arcropolisDisabledPath(target.path);
            if (fs::dirExists(disabled) && !fs::moveDir(disabled, target.path)) return false;
            continue;
        }
        if (!enableIpsFiles(target.path)) return false;
    }

    // pchtxt 生成的 ips 目录
    for (const auto& mod : m_mods) {
        std::string ipsDir = ModInstaller::atmospherePath + "/exefs_patches/" + mod.dirName + "_" + gameDirName;
        if (!enableIpsFiles(ipsDir)) return false;
    }

    return true;
}

fs::RemoveResult ModManager::forceClean(std::stop_token token, std::function<void(int deleted, int total, const char* fileName)> onProgress)
{
    using Clock = std::chrono::steady_clock;
    auto startTime = Clock::now();

    std::string gameDirName = format::gameDirName(m_game.dirPath);
    auto targets = collectAllManagedTargets();

    fs::RemoveResult result{};
    result.status = fs::RemoveResult::Completed;

    for (const auto& target : targets) {
        // contents / ARCropolis 需要同时处理启用目录和禁用目录；IPS 目标直接删除补丁集目录。
        if (target.kind == ModInstaller::targets::ManagedTargetKind::ContentsDirectory ||
            target.kind == ModInstaller::targets::ManagedTargetKind::ArcropolisDirectory) {
            std::string disabledPath = (target.kind == ModInstaller::targets::ManagedTargetKind::ArcropolisDirectory)
                ? arcropolisDisabledPath(target.path)
                : (target.path + "-disable");

            if (fs::dirExists(target.path)) {
                result = fs::removeDirContentsWithProgress(target.path, token, onProgress);
                if (result.status != fs::RemoveResult::Completed) return result;
                fs::removeDirAll(target.path);
            }

            if (fs::dirExists(disabledPath)) {
                result = fs::removeDirContentsWithProgress(disabledPath, token, onProgress);
                if (result.status != fs::RemoveResult::Completed) return result;
                fs::removeDirAll(disabledPath);
            }
            continue;
        }

        if (fs::dirExists(target.path) && !fs::removeDirAll(target.path)) {
            result.status = fs::RemoveResult::FsError;
            result.errorPath = target.path;
            return result;
        }
    }

    // pchtxt 生成的 IPS 目录不对应源模组目录，保留现有按模组名推导的清理方式。
    for (const auto& mod : m_mods) {
        std::string ipsDir = ModInstaller::atmospherePath + "/exefs_patches/" + mod.dirName + "_" + gameDirName;
        if (fs::dirExists(ipsDir) && !fs::removeDirAll(ipsDir)) {
            result.status = fs::RemoveResult::FsError;
            result.errorPath = ipsDir;
            return result;
        }
    }

    // 删除引用计数文件
    std::string refCountPath = m_game.dirPath + config::refCountFile;
    if (fs::fileExists(refCountPath) && !fs::deleteFile(refCountPath)) {
        result.status = fs::RemoveResult::FsError;
        result.errorPath = refCountPath;
        return result;
    }

    // 删除怪猎特殊 pak 安装映射记录
    std::string mhriseMapPath = m_game.dirPath + config::mhriseInstallMapFile;
    if (fs::fileExists(mhriseMapPath) && !fs::deleteFile(mhriseMapPath)) {
        result.status = fs::RemoveResult::FsError;
        result.errorPath = mhriseMapPath;
        return result;
    }

    // 删除饥荒特殊 MOD 安装映射记录
    std::string dontStarveMapPath = m_game.dirPath + config::dontStarveInstallMapFile;
    if (fs::fileExists(dontStarveMapPath) && !fs::deleteFile(dontStarveMapPath)) {
        result.status = fs::RemoveResult::FsError;
        result.errorPath = dontStarveMapPath;
        return result;
    }

    // 清理冲突备份记录
    ModInstaller::conflictBackup::clearGameBackups(format::appIdHex(m_game.appId));

    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - startTime).count();
    result.elapsed = format::elapsed(elapsedMs);
    return result;
}
