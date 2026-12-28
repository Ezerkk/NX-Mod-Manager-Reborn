/**
 * StoreModDetailManager - Store mod detail & download persistence manager
 */

#pragma once

#include "api/mod.hpp"
#include "common/modInfo.hpp"
#include <cstddef>
#include <string>

class StoreModDetailManager {
public:
    StoreModDetailManager(int modId, std::string externalId, std::string providerKey, std::string gameTid);

    void setDetail(api::mod::ModDetail detail);
    api::mod::ModDetail& getDetail();

    /** @brief Build local ModInfo from current store detail */
    ModInfo buildDownloadedModInfo(std::string modDirName, std::string modDir, bool isZip) const;

    /**
     * @brief Create a local mod entry from a downloaded archive or extracted directory
     * @param gameDir Game directory under /mods2/<game>/<tid>
     * @param modDirName Sanitized mod folder name
     * @param stagedPath Downloaded .zip file path OR extracted mod directory path
     * @param isZip True if stagedPath is a .zip file; false if stagedPath is an extracted folder
     * @param out Filled with the new entry on success
     * @return False if the files could not be moved into place (nothing is left behind)
     */
    bool createDownloadedMod(const std::string& gameDir, std::string modDirName, const std::string& stagedPath, bool isZip, ModInfo& out);

    /** @brief Same as createDownloadedMod, also persisting modInfo.json */
    bool saveDownloadedMod(const std::string& gameDir, std::string modDirName, const std::string& stagedPath, bool isZip);

    int modId() const { return m_modId; }
    const std::string& externalId() const { return m_externalId; }
    const std::string& providerKey() const { return m_providerKey; }
    const std::string& gameTid() const { return m_gameTid; }

    size_t selectedFileIndex() const { return m_selectedFileIndex; }
    void setSelectedFileIndex(size_t index) { m_selectedFileIndex = index; }

private:
    int m_modId;
    std::string m_externalId;
    std::string m_providerKey;
    std::string m_gameTid;
    api::mod::ModDetail m_detail;
    size_t m_selectedFileIndex = 0;
};
