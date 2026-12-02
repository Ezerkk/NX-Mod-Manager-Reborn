/**
 * conflictBackup - Reversible per-mod conflict manifest and backup stack (GPL-2.0)
 */

#include "core/modInstaller/conflictBackup.hpp"
#include "common/config.hpp"
#include "utils/appLog.hpp"
#include "utils/fsHelper.hpp"
#include "utils/jsonFile.hpp"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace ModInstaller::conflictBackup {

namespace {

constexpr const char* kSecMeta    = "meta";
constexpr const char* kSecSkipped = "skipped";
constexpr const char* kSecBackups = "backups";
constexpr size_t kFallbackCopyBuf = 64 * 1024;

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string modBackupKey(const std::string& modDirName) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(fnv1a64(modDirName)));
    return std::string(buf);
}

uint64_t parseU64(const std::string& s) {
    if (s.empty()) return 0;
    return std::strtoull(s.c_str(), nullptr, 10);
}

uint64_t allocateSequence(const std::string& gameBackupDir) {
    fs::ensureDir(gameBackupDir);
    std::string seqPath = gameBackupDir + "/seq.json";
    JsonFile seqJson;
    seqJson.load(seqPath);
    uint64_t next = parseU64(seqJson.getString(kSecMeta, "nextSeq", "0")) + 1;
    seqJson.setString(kSecMeta, "nextSeq", std::to_string(next));
    seqJson.save();
    return next;
}

bool copyFileStream(const std::string& srcPath, const std::string& dstPath, void* buf, size_t bufSize) {
    fs::FileReader reader;
    if (reader.open(srcPath) != 0) return false;

    int64_t totalSize = reader.size();
    if (totalSize < 0) return false;

    auto slash = dstPath.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        if (!fs::ensureDir(dstPath.substr(0, slash))) return false;
    }

    fs::FileWriter writer;
    if (writer.open(dstPath, totalSize) != 0) return false;

    std::vector<uint8_t> fallbackBuf;
    void* ioBuf = buf;
    size_t ioLen = bufSize;
    if (!ioBuf || ioLen == 0) {
        fallbackBuf.resize(kFallbackCopyBuf);
        ioBuf = fallbackBuf.data();
        ioLen = fallbackBuf.size();
    }

    int64_t copied = 0;
    while (copied < totalSize) {
        size_t n = reader.read(ioBuf, ioLen);
        if (n == 0) break;
        if (writer.write(ioBuf, n) != 0) return false;
        copied += static_cast<int64_t>(n);
    }

    return copied == totalSize;
}

bool moveOrCopyReplace(const std::string& srcPath, const std::string& dstPath) {
    if (!fs::fileExists(srcPath)) return false;

    auto slash = dstPath.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        fs::ensureDir(dstPath.substr(0, slash));
    }

    fs::deleteFile(dstPath);
    if (fs::moveFile(srcPath, dstPath)) return true;

    if (copyFileStream(srcPath, dstPath, nullptr, 0)) {
        fs::deleteFile(srcPath);
        return true;
    }
    return false;
}

} // namespace

// ── InstallBackupSession ─────────────────────────────────────────────────────

void InstallBackupSession::init(const std::string& gameTid, const std::string& modDirName) {
    m_gameTid = gameTid;
    m_modDirName = modDirName;
    m_gameBackupDir = std::string(config::conflictBackupDir) + gameTid;
    m_modBackupDir = m_gameBackupDir + "/" + modBackupKey(modDirName);
    m_manifestPath = m_modBackupDir + "/manifest.json";
    m_seq = 0;
    m_nextFileIdx = 0;
    m_skipped.clear();
    m_backups.clear();

    // Remove any leftover backup directory from an interrupted previous install of this exact mod
    if (fs::dirExists(m_modBackupDir)) {
        fs::removeDirAll(m_modBackupDir);
    }
}

void InstallBackupSession::recordSkipped(const std::string& targetPath) {
    m_skipped.insert(targetPath);
}

bool InstallBackupSession::backupExistingFile(const std::string& targetPath, void* copyBuf, size_t copyBufSize) {
    if (m_backups.count(targetPath) > 0) return true;
    if (!fs::fileExists(targetPath)) return true;

    if (!fs::ensureDir(m_modBackupDir)) return false;

    std::string bakName = "b_" + std::to_string(m_nextFileIdx++) + ".bak";
    std::string bakPath = m_modBackupDir + "/" + bakName;
    if (!copyFileStream(targetPath, bakPath, copyBuf, copyBufSize)) {
        fs::deleteFile(bakPath);
        return false;
    }

    m_backups.emplace(targetPath, std::move(bakName));
    return true;
}

bool InstallBackupSession::hasBackupFor(const std::string& targetPath) const {
    return m_backups.count(targetPath) > 0;
}

bool InstallBackupSession::commit() {
    if (m_skipped.empty() && m_backups.empty()) {
        if (fs::dirExists(m_modBackupDir)) fs::removeDirAll(m_modBackupDir);
        return true;
    }

    if (!fs::ensureDir(m_modBackupDir)) return false;

    m_seq = allocateSequence(m_gameBackupDir);

    JsonFile manifest;
    manifest.load(m_manifestPath);
    manifest.setString(kSecMeta, "modDirName", m_modDirName);
    manifest.setString(kSecMeta, "seq", std::to_string(m_seq));

    for (const auto& path : m_skipped) {
        manifest.setString(kSecSkipped, path, "1");
    }
    for (const auto& [targetPath, bakName] : m_backups) {
        manifest.setString(kSecBackups, targetPath, bakName);
    }

    bool ok = manifest.save();
    if (ok) {
        appLog::info("ConflictBackup", "Saved manifest for " + m_modDirName +
            " (seq=" + std::to_string(m_seq) +
            " skipped=" + std::to_string(m_skipped.size()) +
            " backups=" + std::to_string(m_backups.size()) + ")");
    }
    return ok;
}

void InstallBackupSession::rollback() {
    for (const auto& [targetPath, bakName] : m_backups) {
        std::string bakPath = m_modBackupDir + "/" + bakName;
        if (!moveOrCopyReplace(bakPath, targetPath)) {
            appLog::warn("ConflictBackup", "Rollback restore failed for " + targetPath);
        }
    }
    if (fs::dirExists(m_modBackupDir)) {
        fs::removeDirAll(m_modBackupDir);
    }
    m_backups.clear();
    m_skipped.clear();
}

// ── UninstallBackupSession ───────────────────────────────────────────────────

void UninstallBackupSession::load(const std::string& gameTid, const std::string& modDirName) {
    m_gameTid = gameTid;
    m_modKey = modBackupKey(modDirName);
    m_gameBackupDir = std::string(config::conflictBackupDir) + gameTid;
    m_modBackupDir = m_gameBackupDir + "/" + m_modKey;
    m_mySeq = 0;
    m_mySkipped.clear();
    m_myBackups.clear();
    m_peers.clear();

    if (!fs::dirExists(m_gameBackupDir)) return;

    // Load this mod's manifest if present
    std::string myManifestPath = m_modBackupDir + "/manifest.json";
    if (fs::fileExists(myManifestPath)) {
        JsonFile mf;
        if (mf.load(myManifestPath)) {
            m_mySeq = parseU64(mf.getString(kSecMeta, "seq", "0"));
            for (const auto& path : mf.getKeys(kSecSkipped)) {
                m_mySkipped.insert(path);
            }
            for (const auto& path : mf.getKeys(kSecBackups)) {
                std::string bak = mf.getString(kSecBackups, path);
                if (!bak.empty()) m_myBackups.emplace(path, std::move(bak));
            }
        }
    }

    // Load peer manifests for backup-stack handoff across arbitrary uninstall orders
    auto subDirs = fs::listSubDirs(m_gameBackupDir);
    for (const auto& key : subDirs) {
        if (key == m_modKey) continue;
        std::string dirPath = m_gameBackupDir + "/" + key;
        std::string mfPath = dirPath + "/manifest.json";
        if (!fs::fileExists(mfPath)) continue;

        JsonFile mf;
        if (!mf.load(mfPath)) continue;

        PeerManifest peer;
        peer.modKey = key;
        peer.dirPath = std::move(dirPath);
        peer.manifestPath = std::move(mfPath);
        peer.seq = parseU64(mf.getString(kSecMeta, "seq", "0"));
        for (const auto& path : mf.getKeys(kSecBackups)) {
            std::string bak = mf.getString(kSecBackups, path);
            if (!bak.empty()) peer.backups.emplace(path, std::move(bak));
        }
        if (!peer.backups.empty()) {
            m_peers.push_back(std::move(peer));
        }
    }
}

bool UninstallBackupSession::handleFile(const std::string& targetPath, ModFileRefCount& refCount) {
    // 1. File was skipped on install ("Keep Existing"): never touch it or refCount
    if (m_mySkipped.count(targetPath) > 0) {
        return true;
    }

    // 2. This mod backed up an earlier file before overwriting or auto-merging it
    auto bakIt = m_myBackups.find(targetPath);
    if (bakIt != m_myBackups.end()) {
        std::string myBakPath = m_modBackupDir + "/" + bakIt->second;

        // Check if a newer installed mod later backed up THIS mod's version
        PeerManifest* nextOwner = nullptr;
        uint64_t bestSeq = std::numeric_limits<uint64_t>::max();
        for (auto& peer : m_peers) {
            if (peer.seq > m_mySeq && peer.seq < bestSeq && peer.backups.count(targetPath) > 0) {
                bestSeq = peer.seq;
                nextOwner = &peer;
            }
        }

        if (nextOwner) {
            // Transfer our earlier backup into the successor's backup slot so uninstalling the successor restores it
            std::string peerBakPath = nextOwner->dirPath + "/" + nextOwner->backups[targetPath];
            moveOrCopyReplace(myBakPath, peerBakPath);
        } else {
            // We are the topmost modifier: restore the previous version right back to disk
            moveOrCopyReplace(myBakPath, targetPath);
        }
        return true;
    }

    // 3. Normal file owned by this mod (not skipped, no backup of our own)
    bool isLastBottomOwner = refCount.decrement(targetPath);
    if (!isLastBottomOwner) {
        // Another installed mod shares this identical base file; keep disk and any peer backups intact
        return true;
    }

    // Check if another installed mod overwrote/merged this file and holds a backup of our copy
    PeerManifest* oldestOverwriter = nullptr;
    uint64_t lowestSeq = std::numeric_limits<uint64_t>::max();
    for (auto& peer : m_peers) {
        if (peer.seq < lowestSeq && peer.backups.count(targetPath) > 0) {
            lowestSeq = peer.seq;
            oldestOverwriter = &peer;
        }
    }

    if (oldestOverwriter) {
        // We are being uninstalled, so oldestOverwriter becomes the new bottom owner:
        // drop its backup of our file and leave the live file on disk untouched.
        auto pIt = oldestOverwriter->backups.find(targetPath);
        if (pIt != oldestOverwriter->backups.end()) {
            fs::deleteFile(oldestOverwriter->dirPath + "/" + pIt->second);
            oldestOverwriter->backups.erase(pIt);
            oldestOverwriter->dirty = true;
        }
        return true;
    }

    // No other mod references or overwrote this file: safe to delete from disk
    fs::deleteFile(targetPath);
    return true;
}

void UninstallBackupSession::finish() {
    for (auto& peer : m_peers) {
        if (!peer.dirty) continue;
        JsonFile mf;
        if (!mf.load(peer.manifestPath)) continue;

        auto existingKeys = mf.getKeys(kSecBackups);
        for (const auto& k : existingKeys) {
            if (peer.backups.count(k) == 0) {
                mf.removeKey(kSecBackups, k);
            }
        }
        bool hasSkipped = !mf.getKeys(kSecSkipped).empty();
        bool hasBackups = !mf.getKeys(kSecBackups).empty();
        if (!hasSkipped && !hasBackups) {
            fs::removeDirAll(peer.dirPath);
        } else {
            mf.save();
        }
    }

    if (fs::dirExists(m_modBackupDir)) {
        fs::removeDirAll(m_modBackupDir);
    }
}

void clearGameBackups(const std::string& gameTid) {
    std::string dir = std::string(config::conflictBackupDir) + gameTid;
    if (fs::dirExists(dir)) {
        fs::removeDirAll(dir);
    }
}

} // namespace ModInstaller::conflictBackup
