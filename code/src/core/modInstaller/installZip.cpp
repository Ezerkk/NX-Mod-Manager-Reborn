/**
 * ModInstaller - ZIP 模组安装与卸载实现
 */

#include "core/modInstaller/installZip.hpp"
#include "core/modInstaller/conflictBackup.hpp"
#include "core/modInstaller/rstbMerger.hpp"
#include "core/modInstaller/utils.hpp"
#include "core/modInstaller/specialRules.hpp"
#include "core/modInstaller/modFileRefCount.hpp"
#include "common/config.hpp"
#include "utils/appLog.hpp"
#include "utils/cheatSanitizer.hpp"
#include "utils/fsHelper.hpp"
#include "utils/zipReader.hpp"
#include "utils/crc32.hpp"
#include "utils/format.hpp"
#include <borealis/core/i18n.hpp>

#include <algorithm>
#include <unordered_map>

namespace ModInstaller {

constexpr int kMaxConflictLogLines = 40; // cap per-file conflict log lines

namespace {

enum class ZipFileAction {
    Write,
    SkipIdentical,
    SkipConflict,
    OverwriteConflict,
    MergeRstb,
    WriteSanitizedCheat,
    MergeCheat,
};

struct ZipModFile {
    const ZipEntry* entry;
    std::string targetPath;   // pchtxt 为空，安装时由转换结果决定
    ZipFileAction action = ZipFileAction::Write;
};

std::vector<ZipModFile> buildModFileList(const std::vector<ZipEntry>& files, const std::string& tid) {
    std::vector<ZipModFile> modFiles;
    for (const auto& entry : files) {
        if (utils::hasDotPathSegment(entry.path)) continue;

        if (utils::isPatchSourceFile(entry.path)) {
            modFiles.push_back({&entry, {}});
        } else {
            std::string target = utils::buildTargetPath(entry.path, tid);
            if (target.empty()) continue;
            modFiles.push_back({&entry, std::move(target)});
        }
    }
    return modFiles;
}

} // namespace

InstallResult installFromZip(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, const std::vector<ModInfo>& allMods, std::function<void(const Progress&)> progressCb, std::stop_token token, ConflictPolicy policy) {

    if (progressCb) progressCb({false, 0, 0, brls::getStr("other/installer/scanningFiles"), 0, 0});

    InstallResult result{};

    std::string zipPath = utils::getZipModFilePath(mod.path);
    if (zipPath.empty()) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/zipNotFound");
        return result;
    }

    ZipReader zip(zipPath);
    if (!zip.isOpen()) {
        result.errorFile = zipPath;
        result.errorMsg = brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    std::string tid = format::appIdHex(game.appId);
    std::string gameDirName = format::gameDirName(game.dirPath);

    auto modFiles = buildModFileList(zip.files(), tid);
    int totalFiles = static_cast<int>(modFiles.size());
    if (totalFiles == 0) {
        result.errorFile = zipPath;
        result.errorMsg = brls::getStr("other/installer/invalidModStructure");
        return result;
    }

    SpecialModInstallRules specialRules;
    if (!specialRules.init(modGameType, mod, game)) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/specialRulesInitFailed");
        return result;
    }

    if (progressCb) progressCb({false, 0, totalFiles, brls::getStr("other/installer/scanningFiles"), 0, 0});

    // 分配缓冲区
    utils::InstallBuf buf;
    if (!buf.alloc()) {
        result.errorMsg = brls::getStr("other/installer/memAllocFailed");
        return result;
    }

    ModFileRefCount refCount;
    refCount.load(game.dirPath + config::refCountFile);

    if (progressCb) progressCb({false, 0, totalFiles, brls::getStr("other/installer/detectingConflicts"), 0, 0});

    int copiedFiles = 0;
    std::unordered_map<int, std::vector<uint8_t>> mergedPayloads;

    // CRC 冲突检测（独立阶段，避免与解压写入交替刷 FS 缓存）
    for (int i = 0; i < totalFiles; ++i) {
        if (token.stop_requested()) return result;
        if (modFiles[i].targetPath.empty()) continue;
        if (!specialRules.apply(modFiles[i].targetPath)) {
            result.errorFile = modFiles[i].targetPath;
            result.errorMsg = brls::getStr("other/installer/mhrisePatchNoLimit");
            return result;
        }

        int64_t diskCrc = crc::fromFile(modFiles[i].targetPath.c_str(), buf.crc, crcBufSize, &token);
        if (token.stop_requested()) return result;
        if (diskCrc < 0) {
            if (cheatSanitizer::isAtmosphereCheatTxtPath(modFiles[i].targetPath) &&
                modFiles[i].entry->uncompressedSize > 0 &&
                modFiles[i].entry->uncompressedSize <= 2 * 1024 * 1024) {
                std::vector<uint8_t> srcBytes(static_cast<size_t>(modFiles[i].entry->uncompressedSize));
                size_t got = zip.readFile(*modFiles[i].entry, srcBytes.data(), srcBytes.size());
                if (got == srcBytes.size()) {
                    std::string srcStr(reinterpret_cast<const char*>(srcBytes.data()), srcBytes.size());
                    auto san = cheatSanitizer::sanitizeText(srcStr);
                    if (!san.txtContent.empty()) {
                        mergedPayloads.emplace(i, std::vector<uint8_t>(san.txtContent.begin(), san.txtContent.end()));
                        modFiles[i].action = ZipFileAction::WriteSanitizedCheat;
                    }
                }
            }
            continue;
        }

        if (static_cast<uint32_t>(diskCrc) == modFiles[i].entry->crc32) {
            modFiles[i].action = ZipFileAction::SkipIdentical;
            ++copiedFiles;
            refCount.increment(modFiles[i].targetPath);
            if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/detectingConflicts"), 0, 0});
            continue;
        }

        // Auto-merge Atmosphere cheat .txt files (deduplicated & strictly dmnt:cht compliant)
        if (cheatSanitizer::isAtmosphereCheatTxtPath(modFiles[i].targetPath) &&
            modFiles[i].entry->uncompressedSize > 0 &&
            modFiles[i].entry->uncompressedSize <= 2 * 1024 * 1024) {
            auto diskBytes = fs::readFile(modFiles[i].targetPath);
            std::vector<uint8_t> srcBytes(static_cast<size_t>(modFiles[i].entry->uncompressedSize));
            size_t got = zip.readFile(*modFiles[i].entry, srcBytes.data(), srcBytes.size());
            if (got == srcBytes.size() && !diskBytes.empty()) {
                std::string diskStr(reinterpret_cast<const char*>(diskBytes.data()), diskBytes.size());
                std::string srcStr(reinterpret_cast<const char*>(srcBytes.data()), srcBytes.size());
                auto merged = cheatSanitizer::mergeTexts(diskStr, srcStr);
                if (!merged.txtContent.empty()) {
                    mergedPayloads.emplace(i, std::vector<uint8_t>(merged.txtContent.begin(), merged.txtContent.end()));
                    modFiles[i].action = ZipFileAction::MergeCheat;
                    result.mergedCount++;
                    continue;
                }
            }
        }

        // Auto-merge BotW ResourceSizeTable (RSTB) transparently when valid
        if (rstb::isRstbPath(modFiles[i].targetPath) &&
            modFiles[i].entry->uncompressedSize > 0 &&
            modFiles[i].entry->uncompressedSize <= 8 * 1024 * 1024) {
            auto diskBytes = fs::readFile(modFiles[i].targetPath);
            std::vector<uint8_t> srcBytes(static_cast<size_t>(modFiles[i].entry->uncompressedSize));
            size_t got = zip.readFile(*modFiles[i].entry, srcBytes.data(), srcBytes.size());
            std::vector<uint8_t> merged;
            if (got == srcBytes.size() && !diskBytes.empty() && rstb::mergeBytes(diskBytes, srcBytes, merged)) {
                mergedPayloads.emplace(i, std::move(merged));
                modFiles[i].action = ZipFileAction::MergeRstb;
                result.mergedCount++;
                continue;
            }
        }

        if (policy == ConflictPolicy::Ask) {
            if (result.conflictCount == 0) {
                if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/checkingConflicts"), 0, 0});
                result.errorFile = modFiles[i].targetPath;
                result.conflictMod = utils::findConflictModName(modFiles[i].targetPath, modFiles[i].entry->crc32, allMods, buf.crc, crcBufSize, &token);
                result.errorMsg = brls::getStr("other/installer/modConflict");
            }
            result.conflictCount++;
            if (utils::isCoreTablePath(modFiles[i].targetPath)) result.coreTableConflictCount++;
        } else if (policy == ConflictPolicy::SkipExisting) {
            modFiles[i].action = ZipFileAction::SkipConflict;
            ++copiedFiles;
            result.skippedCount++;
            if (result.skippedCount <= kMaxConflictLogLines) appLog::info("Installer", "Kept existing (conflict): " + modFiles[i].targetPath);
        } else {
            modFiles[i].action = ZipFileAction::OverwriteConflict;
            result.overwrittenCount++;
            if (result.overwrittenCount <= kMaxConflictLogLines) appLog::info("Installer", "Overwrote with backup: " + modFiles[i].targetPath);
        }
    }

    if (policy == ConflictPolicy::Ask && result.conflictCount > 0) {
        appLog::info("Installer", "Conflict for '" + mod.displayName + "': " + std::to_string(result.conflictCount) +
                                      " file(s), owner='" + result.conflictMod + "', first=" + result.errorFile);
        return result;
    }

    conflictBackup::InstallBackupSession backupSession;
    backupSession.init(tid, mod.dirName);
    for (const auto& mf : modFiles) {
        if (mf.action == ZipFileAction::SkipConflict && !mf.targetPath.empty()) {
            backupSession.recordSkipped(mf.targetPath);
        }
    }

    // 创建目录
    if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/buildingDirs"), 0, 0});

    auto targetDirs = utils::buildTargetDirs(zip.dirs(), tid, true);
    std::vector<std::string> writtenFiles;

    for (auto& targetDir : targetDirs) specialRules.applyDirectory(targetDir);

    utils::CreateDirsResult dirResult = utils::createDirs(targetDirs);
    if (!dirResult.success) {
        backupSession.rollback();
        utils::rollback(writtenFiles, targetDirs, progressCb);
        result.errorFile = dirResult.errorPath;
        result.errorMsg = dirResult.errorMsg;
        return result;
    }

    bool cancelled = false;
    bool failed = false;
    std::vector<std::string> sessionIpsPaths;
    // Build ids the mod already patches with a ready-made Atmosphere IPS: a pchtxt for the same build is the
    // emulator / optional copy of that patch and must not be applied twice
    std::vector<std::string> shippedIpsBuildIds;
    for (const auto& f : modFiles) {
        if (utils::isExefsBuildIdIps(f.entry->path)) shippedIpsBuildIds.push_back(utils::ipsBuildIdFromPath(f.entry->path));
    }

    // 解压 + 写入
    for (int i = 0; i < totalFiles; ++i) {
        if (token.stop_requested()) {
            cancelled = true;
            break;
        }
        if (modFiles[i].action == ZipFileAction::SkipIdentical || modFiles[i].action == ZipFileAction::SkipConflict) continue;

        const char* fileName = utils::lastSegment(modFiles[i].entry->path);

        // Sanitized Atmosphere cheat .txt (new file on SD)
        if (modFiles[i].action == ZipFileAction::WriteSanitizedCheat) {
            const auto& payload = mergedPayloads[i];
            uint32_t rc = fs::writeFile(modFiles[i].targetPath, payload.data(), payload.size());
            if (rc != 0) {
                writtenFiles.push_back(modFiles[i].targetPath);
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                break;
            }
            writtenFiles.push_back(modFiles[i].targetPath);
            if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(modFiles[i].targetPath)) {
                appLog::info("Installer", "Removed empty/corrupt toggles.txt next to " + modFiles[i].targetPath);
            }
            appLog::info("Installer", "Installed cheat: " + modFiles[i].targetPath + " (" + std::to_string(payload.size()) + " B)");
            ++copiedFiles;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, 0});
            continue;
        }

        // Auto-merged BotW RSTB or Atmosphere cheat .txt
        if (modFiles[i].action == ZipFileAction::MergeRstb || modFiles[i].action == ZipFileAction::MergeCheat) {
            if (!backupSession.backupExistingFile(modFiles[i].targetPath, buf.crc, crcBufSize)) {
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
                failed = true;
                break;
            }
            const auto& payload = mergedPayloads[i];
            uint32_t rc = fs::writeFile(modFiles[i].targetPath, payload.data(), payload.size());
            if (rc != 0) {
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                break;
            }
            if (modFiles[i].action == ZipFileAction::MergeCheat) {
                if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(modFiles[i].targetPath)) {
                    appLog::info("Installer", "Removed empty/corrupt toggles.txt next to " + modFiles[i].targetPath);
                }
                appLog::info("Installer", "Merged cheat: " + modFiles[i].targetPath + " (" + std::to_string(payload.size()) + " B)");
            } else {
                appLog::info("Installer", "Merged RSTB: " + modFiles[i].targetPath + " (" + std::to_string(payload.size()) + " B)");
            }
            ++copiedFiles;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, 0});
            continue;
        }

        // pchtxt → 转换为 IPS 写入
        if (modFiles[i].targetPath.empty()) {

            if (progressCb) progressCb({false, copiedFiles + 1, totalFiles, fileName, 0, modFiles[i].entry->uncompressedSize});

            size_t pchtxtSize = zip.readFile(*modFiles[i].entry, buf.io, ioBufSize);
            if (pchtxtSize == 0) {
                result.errorFile = modFiles[i].entry->path;
                result.errorMsg = brls::getStr("other/installer/readPchtxtFailed");
                failed = true;
                break;
            }

            auto pchtxt = utils::isExefsBuildIdIps(modFiles[i].entry->path)
                              ? utils::writeIpsPatch(buf.io, pchtxtSize, fileName, mod.dirName, gameDirName, sessionIpsPaths)
                              : utils::writePchtxt(buf.io, pchtxtSize, mod.dirName, gameDirName, sessionIpsPaths, &shippedIpsBuildIds);
            for (const auto& p : pchtxt.newIpsPaths) writtenFiles.push_back(p);
            if (!pchtxt.ipsDir.empty() &&
                std::find(targetDirs.begin(), targetDirs.end(), pchtxt.ipsDir) == targetDirs.end()) {
                targetDirs.push_back(pchtxt.ipsDir);
            }
            if (!pchtxt.success) {
                result.errorFile = pchtxt.ipsDir.empty() ? modFiles[i].entry->path : pchtxt.ipsDir;
                result.errorMsg = pchtxt.errorMsg;
                failed = true;
                break;
            }
            if (pchtxt.skippedLines > 0) {
                appLog::warn("Installer", "pchtxt " + std::string(fileName) + ": ignored " +
                    std::to_string(pchtxt.skippedLines) + " malformed line(s)");
            }
            ++copiedFiles;
            continue;
        }

        bool isOverwrite = (modFiles[i].action == ZipFileAction::OverwriteConflict);
        if (isOverwrite) {
            if (!backupSession.backupExistingFile(modFiles[i].targetPath, buf.crc, crcBufSize)) {
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
                failed = true;
                break;
            }
        }

        // 普通文件
        if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, modFiles[i].entry->uncompressedSize});

        // 小文件：一次性解压 + 写入
        if (modFiles[i].entry->uncompressedSize <= static_cast<int64_t>(ioBufSize)) {
            size_t bytesRead = zip.readFile(*modFiles[i].entry, buf.io, ioBufSize);

            if (bytesRead == 0 && modFiles[i].entry->uncompressedSize > 0) {
                result.errorFile = modFiles[i].entry->path;
                result.errorMsg = brls::getStr("other/installer/zipExtractFailed");
                failed = true;
                break;
            }

            uint32_t rc = fs::writeFile(modFiles[i].targetPath, buf.io, bytesRead);
            if (rc != 0) {
                if (!isOverwrite) writtenFiles.push_back(modFiles[i].targetPath);
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                break;
            }

            if (!isOverwrite) writtenFiles.push_back(modFiles[i].targetPath);
            ++copiedFiles;
            continue;
        }

        if (!zip.beginRead(*modFiles[i].entry)) {
            result.errorFile = modFiles[i].entry->path;
            result.errorMsg = brls::getStr("other/installer/zipReadFailed");
            failed = true;
            break;
        }

        // 大文件：流式分块读写
        fs::FileWriter writer;
        uint32_t rc = writer.open(modFiles[i].targetPath, modFiles[i].entry->uncompressedSize);
        if (rc != 0) {
            zip.endRead();
            result.errorFile = modFiles[i].targetPath;
            result.errorMsg = brls::getStr("other/installer/createFileFailed", format::resultHex(rc));
            failed = true;
            break;
        }

        int64_t written = 0;
        bool writeError = false;
        size_t bytesRead;

        while ((bytesRead = zip.read(buf.io, ioBufSize)) > 0) {
            if (token.stop_requested()) {
                cancelled = true;
                break;
            }

            rc = writer.write(buf.io, bytesRead);
            if (rc != 0) {
                result.errorFile = modFiles[i].targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                writeError = true;
                break;
            }

            written += static_cast<int64_t>(bytesRead);
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, written, modFiles[i].entry->uncompressedSize});
        }

        bool intact = zip.endRead();

        // The target was created at full size: a damaged ZIP would leave it padded with zeros and crash the game
        if (!writeError && !cancelled && (!intact || written != modFiles[i].entry->uncompressedSize)) {
            result.errorFile = modFiles[i].entry->path;
            result.errorMsg = brls::getStr("other/installer/zipReadFailed");
            writeError = true;
        }

        if (writeError || cancelled) {
            if (!isOverwrite) writtenFiles.push_back(modFiles[i].targetPath);
            if (writeError) failed = true;
            break;
        }

        if (!isOverwrite) writtenFiles.push_back(modFiles[i].targetPath);
        ++copiedFiles;
    }

    // 失败或取消 → 回滚（先恢复备份文件，再清理新建文件与空目录）
    // Without the manifest, uninstalling could never give the replaced files back: undo the install instead
    if (!failed && !cancelled && !backupSession.commit()) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
        failed = true;
    }
    if (failed || cancelled) {
        backupSession.rollback();
        utils::rollback(writtenFiles, targetDirs, progressCb);
        return result;
    }

    fs::deleteFile(contentsPath + "/" + tid + "/romfs_metadata.bin");
    refCount.save();
    specialRules.save();
    appLog::info("Installer", "Installed zip mod '" + mod.dirName + "' (files=" + std::to_string(totalFiles) +
        " merged=" + std::to_string(result.mergedCount) +
        " skipped=" + std::to_string(result.skippedCount) +
        " overwritten=" + std::to_string(result.overwrittenCount) + ")");
    result.success = true;
    return result;
}

UninstallResult uninstallZip(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, std::function<void(const Progress&)> progressCb) {

    if (progressCb) progressCb({false, 0, 0, brls::getStr("other/installer/scanningFiles"), 0, 0});

    UninstallResult result{};

    std::string zipPath = utils::getZipModFilePath(mod.path);
    if (zipPath.empty()) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/zipNotFound");
        return result;
    }

    ZipReader zip(zipPath);
    if (!zip.isOpen()) {
        result.errorFile = zipPath;
        result.errorMsg = brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    const auto& files = zip.files();
    if (files.empty()) {
        result.errorFile = zipPath;
        result.errorMsg = brls::getStr("other/installer/zipNoFiles");
        return result;
    }
    
    int totalFiles = static_cast<int>(files.size());
    if (progressCb) progressCb({false, 0, totalFiles, brls::getStr("other/installer/scanningDirs"), 0, 0});

    std::string tid = format::appIdHex(game.appId);
    std::string gameDirName = format::gameDirName(game.dirPath);
    fs::deleteFile(contentsPath + "/" + tid + "/romfs_metadata.bin");
    auto targetDirs = utils::buildTargetDirs(zip.dirs(), tid);

    SpecialModUninstallRules specialRules;
    if (!specialRules.init(modGameType, mod, game, tid)) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/specialUninstallRulesInitFailed");
        return result;
    }

    for (auto& targetDir : targetDirs) specialRules.applyDirectory(targetDir);

    ModFileRefCount refCount;
    refCount.load(game.dirPath + config::refCountFile);

    conflictBackup::UninstallBackupSession backupSession;
    backupSession.load(tid, mod.dirName);

    // 遍历 files，逐个删除
    for (int i = 0; i < totalFiles; ++i) {
        const auto& entry = files[i];
        const char* fileName = utils::lastSegment(entry.path);
        // Mirror the install-side filter: dot paths (macOS "._" forks, hidden files) were never installed
        if (utils::hasDotPathSegment(entry.path)) continue;

        if (utils::isPatchSourceFile(entry.path)) {
            if (progressCb) progressCb({false, i + 1, totalFiles, fileName, 0, 0});
            utils::removePchtxt(mod.dirName, gameDirName);
            // Builds before v1.2.2 copied emulator-layout IPS into contents/<TID>/exefs, where it was never applied
            if (utils::isExefsBuildIdIps(entry.path)) {
                std::string legacy = utils::buildTargetPath(entry.path, tid);
                if (!legacy.empty() && fs::fileExists(legacy)) fs::deleteFile(legacy);
            }
            continue;
        }

        std::string targetPath = utils::buildTargetPath(entry.path, tid);
        if (targetPath.empty()) continue;
        if (!specialRules.apply(targetPath)) {
            result.errorFile = targetPath;
            result.errorMsg = brls::getStr("other/installer/specialUninstallRulesApplyFailed");
            return result;
        }

        if (progressCb) progressCb({false, i + 1, totalFiles, fileName, 0, 0});

        backupSession.handleFile(targetPath, refCount);
        if (cheatSanitizer::isAtmosphereCheatTxtPath(targetPath)) {
            if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(targetPath)) {
                appLog::info("Installer", "Removed empty/corrupt toggles.txt during uninstall: " + targetPath);
            }
        }
    }

    // 遍历 dirs，倒序清理空目录
    for (int i = static_cast<int>(targetDirs.size()) - 1; i >= 0; --i) {
        fs::deleteEmptyDir(targetDirs[i]);
    }

    backupSession.finish();
    refCount.save();
    if (!specialRules.save()) {
        result.errorMsg = brls::getStr("other/installer/mhriseReorderFailed");
        return result;
    }
    result.success = true;
    return result;
}

} // namespace ModInstaller
