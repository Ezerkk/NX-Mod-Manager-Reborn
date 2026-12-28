/**
 * StoreModDetailManager implementation
 */

#include "core/storeModDetailManager.hpp"
#include "common/config.hpp"
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/jsonFile.hpp"

StoreModDetailManager::StoreModDetailManager(int modId, std::string externalId, std::string providerKey, std::string gameTid)
    : m_modId(modId)
    , m_externalId(std::move(externalId))
    , m_providerKey(std::move(providerKey))
    , m_gameTid(std::move(gameTid)) {
}

void StoreModDetailManager::setDetail(api::mod::ModDetail detail) {
    m_detail = std::move(detail);
    m_selectedFileIndex = 0;
}

api::mod::ModDetail& StoreModDetailManager::getDetail() {
    return m_detail;
}

ModInfo StoreModDetailManager::buildDownloadedModInfo(std::string modDirName, std::string modDir, bool isZip) const {
    ModInfo info;
    info.displayName = m_detail.modName;
    info.type        = m_detail.modType.empty() ? "other" : m_detail.modType;
    info.description = m_detail.description;
    info.modVersion  = m_detail.modVersion;
    info.gameVersion = m_detail.gameVersion;
    info.author      = m_detail.author;
    info.authorLink  = m_detail.authorLink.empty() ? m_detail.profileUrl : m_detail.authorLink;
    int64_t bytes    = m_detail.fileSize;
    if (m_selectedFileIndex < m_detail.files.size() && m_detail.files[m_selectedFileIndex].fileSize > 0) {
        bytes = m_detail.files[m_selectedFileIndex].fileSize;
    }
    info.size        = bytes > 0 ? format::fileSize(bytes) : "";
    info.modID       = m_detail.modId;
    info.fileCrc32   = api::mod::fileFingerprint(m_detail, m_selectedFileIndex);
    info.providerKey = m_detail.providerKey;
    info.externalId  = m_detail.externalId;
    info.isInstalled = false;
    info.hasUpdate   = false;
    info.isZip       = isZip;
    info.dirName     = std::move(modDirName);
    info.path        = std::move(modDir);
    return info;
}

bool StoreModDetailManager::createDownloadedMod(const std::string& gameDir, std::string modDirName, const std::string& stagedPath, bool isZip, ModInfo& out) {
    std::string modDir = fs::ensureUniqueDirPath(gameDir + "/" + modDirName);
    modDirName = modDir.substr(modDir.rfind('/') + 1);

    if (isZip) {
        if (!fs::ensureDir(modDir) || !fs::moveFile(stagedPath, modDir + "/" + modDirName + ".zip")) {
            fs::deleteFile(stagedPath);
            fs::deleteEmptyDir(modDir);
            return false;
        }
    } else if (!fs::moveDir(stagedPath, modDir)) {
        fs::removeDirAll(stagedPath);
        return false;
    }

    m_detail.downloaded = true;
    out = buildDownloadedModInfo(std::move(modDirName), std::move(modDir), isZip);
    return true;
}

bool StoreModDetailManager::saveDownloadedMod(const std::string& gameDir, std::string modDirName, const std::string& stagedPath, bool isZip) {
    ModInfo info;
    if (!createDownloadedMod(gameDir, std::move(modDirName), stagedPath, isZip, info)) return false;

    JsonFile modJson;
    modJson.load(gameDir + config::modInfoFile);
    modJson.setString(info.dirName, "displayName", info.displayName);
    modJson.setString(info.dirName, "type", info.type);
    modJson.setString(info.dirName, "description", info.description);
    modJson.setString(info.dirName, "modVersion", info.modVersion);
    modJson.setString(info.dirName, "gameVersion", info.gameVersion);
    modJson.setString(info.dirName, "author", info.author);
    modJson.setString(info.dirName, "authorLink", info.authorLink);
    modJson.setString(info.dirName, "size", info.size);
    modJson.setString(info.dirName, "modID", std::to_string(info.modID));
    modJson.setString(info.dirName, "fileCrc32", info.fileCrc32);
    modJson.setString(info.dirName, "providerKey", info.providerKey);
    modJson.setString(info.dirName, "externalId", info.externalId);
    modJson.save();

    return true;
}
