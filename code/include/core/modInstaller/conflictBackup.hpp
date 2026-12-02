/**
 * conflictBackup - Reversible per-mod conflict manifest and backup stack (GPL-2.0)
 *
 * Stores conflict decisions (skipped files, backed-up overwritten/merged files) under
 * /config/NX-Mod-Manager/backups/<TID>/<modKey>/ (completely outside /mods2/ so
 * GameManager/ModManager never misidentify backups as games or mods).
 *
 * Preserves a full backup chain so mods can be installed AND uninstalled in ANY order
 * without deleting or losing files belonging to other active mods.
 */

#pragma once

#include "core/modInstaller/modFileRefCount.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ModInstaller::conflictBackup {

/** @brief Per-mod conflict backup session used during install */
class InstallBackupSession {
public:
    void init(const std::string& gameTid, const std::string& modDirName);

    /** @brief Record a conflicting file that was skipped (Keep Existing) so uninstall never touches it */
    void recordSkipped(const std::string& targetPath);

    /**
     * @brief Back up an existing file on disk before overwriting or auto-merging it.
     * @param copyBuf Reusable scratch buffer for streaming file copy (avoids heap churn)
     * @return true if existing file was safely backed up
     */
    bool backupExistingFile(const std::string& targetPath, void* copyBuf, size_t copyBufSize);

    /** @brief Persist manifest after install succeeds (removes backup dir if nothing was recorded) */
    bool commit();

    /** @brief Restore every backed-up file to its original targetPath and clean up backup dir */
    void rollback();

    bool hasBackupFor(const std::string& targetPath) const;

private:
    std::string m_gameTid;
    std::string m_modDirName;
    std::string m_gameBackupDir;
    std::string m_modBackupDir;
    std::string m_manifestPath;
    uint64_t m_seq = 0;
    int m_nextFileIdx = 0;
    std::unordered_set<std::string> m_skipped;
    std::unordered_map<std::string, std::string> m_backups; // targetPath -> backup filename (e.g. "b_0.bak")
};

/** @brief Uninstall helper that restores backups or transfers ownership cleanly in any uninstall order */
class UninstallBackupSession {
public:
    void load(const std::string& gameTid, const std::string& modDirName);

    /**
     * @brief Handle uninstalling one targetPath for this mod, respecting skipped files,
     *        backup stacks, and shared-file refCount.
     * @return true if the file was completely handled (caller must NOT delete targetPath)
     */
    bool handleFile(const std::string& targetPath, ModFileRefCount& refCount);

    /** @brief Remove this mod's backup directory and save any updated peer manifests */
    void finish();

private:
    struct PeerManifest {
        std::string modKey;
        std::string dirPath;
        std::string manifestPath;
        uint64_t seq = 0;
        std::unordered_map<std::string, std::string> backups;
        bool dirty = false;
    };

    std::string m_gameTid;
    std::string m_modKey;
    std::string m_gameBackupDir;
    std::string m_modBackupDir;
    uint64_t m_mySeq = 0;
    std::unordered_set<std::string> m_mySkipped;
    std::unordered_map<std::string, std::string> m_myBackups;
    std::vector<PeerManifest> m_peers;
};

/** @brief Remove all stored conflict backups for a game (used by forceClean and resetState) */
void clearGameBackups(const std::string& gameTid);

} // namespace ModInstaller::conflictBackup
