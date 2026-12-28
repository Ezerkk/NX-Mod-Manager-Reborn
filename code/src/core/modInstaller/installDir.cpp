/**
 * ModInstaller - 目录模组安装与卸载实现
 */

#include "core/modInstaller/installDir.hpp"
#include "core/modInstaller/conflictBackup.hpp"
#include "core/modInstaller/rstbMerger.hpp"
#include "core/modInstaller/utils.hpp"
#include "core/modInstaller/specialRules.hpp"
#include "utils/appLog.hpp"
#include "utils/archiveExtractor.hpp"
#include "utils/cheatSanitizer.hpp"
#include "utils/fsHelper.hpp"
#include "utils/crc32.hpp"
#include "utils/format.hpp"
#include "core/modInstaller/modFileRefCount.hpp"
#include <borealis/core/i18n.hpp>
#include "common/config.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ModInstaller {

constexpr int kMaxConflictLogLines = 40; // cap per-file conflict log lines

namespace {

constexpr int64_t smallFileThreshold = 8 * 1024 * 1024;   // 8MB
constexpr size_t cacheMemLimit = 32 * 1024 * 1024;        // 32MB

enum class FileAction {
    Write,
    SkipIdentical,
    SkipConflict,
    OverwriteConflict,
    MergeRstb,
    WriteSanitizedCheat,
    MergeCheat,
};

struct DirModFile {
    std::string sourcePath;
    std::string targetPath;   // pchtxt 为空，安装时由转换结果决定
    int64_t size;
    FileAction action = FileAction::Write;
};

struct DirScanResult {
    bool success = false;
    std::string errorPath;
    std::string errorMsg;
    std::vector<std::string> dirs;
    std::vector<DirModFile> files;
};

DirScanResult scanDirMod(const std::string& modPath, const std::string& tid, bool skipDotEntries, std::function<void(const Progress&)> progressCb, std::stop_token token) {
    DirScanResult result;

    std::vector<std::string> rawDirs;
    std::vector<std::string> stack;
    stack.push_back(modPath);
    const size_t baseLen = modPath.size();

    while (!stack.empty()) {
        if (token.stop_requested()) return result;

        std::string curPath = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        uint32_t openRc = reader.open(curPath);
        if (openRc != 0) {
            result.errorPath = curPath;
            result.errorMsg = brls::getStr("other/installer/openDirFailed", format::resultHex(openRc));
            return result;
        }

        std::vector<fs::DirEntry> batch;
        while (true) {
            uint32_t readRc = reader.read(batch);
            if (readRc != 0) {
                result.errorPath = curPath;
                result.errorMsg = brls::getStr("other/installer/readDirFailed", format::resultHex(readRc));
                return result;
            }
            if (batch.empty()) break;

            for (auto& e : batch) {
                if (token.stop_requested()) return result;
                if (skipDotEntries && !e.name.empty() && e.name[0] == '.') continue;

                std::string fullPath = curPath + "/" + e.name;
                std::string relPath = fullPath.substr(baseLen + 1);

                if (!e.isFile) {
                    rawDirs.push_back(relPath);
                    stack.push_back(std::move(fullPath));
                    continue;
                }

                auto endsWithPchtxt = [](const std::string& p) {
                    if (p.size() < 7) return false;
                    const char* suf = ".pchtxt";
                    size_t off = p.size() - 7;
                    for (size_t k = 0; k < 7; ++k) {
                        char c = p[off + k];
                        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                        if (c != suf[k]) return false;
                    }
                    return true;
                };
                if (endsWithPchtxt(relPath) || utils::isExefsBuildIdIps(relPath)) {
                    result.files.push_back({std::move(fullPath), {}, e.fileSize});
                    int totalFiles = static_cast<int>(result.files.size());
                    if (progressCb && (totalFiles % 1000 == 0)) progressCb({false, 0, totalFiles, brls::getStr("other/installer/scanningFiles"), 0, 0});
                    continue;
                }

                std::string target = utils::buildTargetPath(relPath, tid);
                if (target.empty()) continue;
                result.files.push_back({std::move(fullPath), std::move(target), e.fileSize});
                int totalFiles = static_cast<int>(result.files.size());
                if (progressCb && (totalFiles % 1000 == 0)) progressCb({false, 0, totalFiles, brls::getStr("other/installer/scanningFiles"), 0, 0});
            }
        }
    }

    result.dirs = utils::buildTargetDirs(rawDirs, tid);
    result.success = true;
    return result;
}

} // namespace

InstallResult installFromDir(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, const std::vector<ModInfo>& allMods, std::function<void(const Progress&)> progressCb, std::stop_token token, ConflictPolicy policy) {

    if (progressCb) progressCb({false, 0, 0, brls::getStr("other/installer/scanningFiles"), 0, 0});

    InstallResult result{};
    std::string tid = format::appIdHex(game.appId);
    std::string gameDirName = format::gameDirName(game.dirPath);

    // 扫描
    auto scan = scanDirMod(mod.path, tid, true, progressCb, token);

    if (!scan.success) {
        result.errorFile = scan.errorPath;
        result.errorMsg = scan.errorMsg;
        return result;
    }

    // 校验（若未找到标准目录或同模组内多变体路径冲突，自动尝试 Switch 结构适配后再扫描）
    auto hasInternalCollision = [&]() {
        std::unordered_set<std::string> seen;
        for (const auto& f : scan.files) {
            if (f.targetPath.empty()) continue;
            std::string low = f.targetPath;
            std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (!seen.insert(std::move(low)).second) return true;
        }
        return false;
    };

    int totalFiles = static_cast<int>(scan.files.size());
    if (totalFiles == 0 || hasInternalCollision()) {
        if (archiveExtractor::normalizeExtractedModDir(mod.path, tid, mod.dirName)) {
            scan = scanDirMod(mod.path, tid, true, progressCb, token);
            if (!scan.success) {
                result.errorFile = scan.errorPath;
                result.errorMsg = scan.errorMsg;
                return result;
            }
            totalFiles = static_cast<int>(scan.files.size());
        }
    }
    if (totalFiles == 0) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/invalidModStructure");
        return result;
    }

    SpecialModInstallRules specialRules;
    if (!specialRules.init(modGameType, mod, game)) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/specialRulesInitFailed");
        return result;
    }

    // 分配缓冲区
    utils::InstallBuf buf;
    if (!buf.alloc()) {
        result.errorMsg = brls::getStr("other/installer/memAllocFailed");
        return result;
    }

    // 引用计数
    ModFileRefCount refCount;
    refCount.load(game.dirPath + config::refCountFile);

    if (progressCb) progressCb({false, 0, totalFiles, brls::getStr("other/installer/detectingConflicts"), 0, 0});

    int copiedFiles = 0;
    std::unordered_map<int, std::vector<uint8_t>> mergedPayloads;

    for (int i = 0; i < totalFiles; ++i) {
        if (token.stop_requested()) return result;
        auto& file = scan.files[i];
        if (file.targetPath.empty()) continue;
        if (!specialRules.apply(file.targetPath)) {
            result.errorFile = file.targetPath;
            result.errorMsg = brls::getStr("other/installer/mhrisePatchNoLimit");
            return result;
        }

        int64_t diskCrc = crc::fromFile(file.targetPath.c_str(), buf.crc, crcBufSize, &token);
        if (token.stop_requested()) return result;
        if (diskCrc < 0) {
            if (cheatSanitizer::isAtmosphereCheatTxtPath(file.targetPath) &&
                file.size > 0 && file.size <= 2 * 1024 * 1024) {
                auto srcBytes = fs::readFile(file.sourcePath);
                if (!srcBytes.empty()) {
                    std::string srcStr(reinterpret_cast<const char*>(srcBytes.data()), srcBytes.size());
                    auto san = cheatSanitizer::sanitizeText(srcStr);
                    if (!san.txtContent.empty()) {
                        mergedPayloads.emplace(i, std::vector<uint8_t>(san.txtContent.begin(), san.txtContent.end()));
                        file.action = FileAction::WriteSanitizedCheat;
                        if (san.droppedInvalid > 0 || san.droppedLimit > 0) {
                            appLog::info("Installer", "Sanitized cheat " + file.targetPath +
                                " (kept=" + std::to_string(san.titles.size()) +
                                " invalid=" + std::to_string(san.droppedInvalid) +
                                " trimmed=" + std::to_string(san.droppedLimit) + ")");
                        }
                    }
                }
            }
            continue;
        }

        int64_t srcCrc = crc::fromFile(file.sourcePath.c_str(), buf.crc, crcBufSize, &token);
        if (token.stop_requested()) return result;
        if (srcCrc >= 0 && static_cast<uint32_t>(srcCrc) == static_cast<uint32_t>(diskCrc)) {
            file.action = FileAction::SkipIdentical;
            ++copiedFiles;
            refCount.increment(file.targetPath);
            if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/detectingConflicts"), 0, 0});
            continue;
        }

        // Auto-merge Atmosphere cheat .txt files (deduplicated & strictly dmnt:cht compliant)
        if (cheatSanitizer::isAtmosphereCheatTxtPath(file.targetPath) &&
            file.size > 0 && file.size <= 2 * 1024 * 1024) {
            auto diskBytes = fs::readFile(file.targetPath);
            auto srcBytes = fs::readFile(file.sourcePath);
            if (!diskBytes.empty() && !srcBytes.empty()) {
                std::string diskStr(reinterpret_cast<const char*>(diskBytes.data()), diskBytes.size());
                std::string srcStr(reinterpret_cast<const char*>(srcBytes.data()), srcBytes.size());
                auto merged = cheatSanitizer::mergeTexts(diskStr, srcStr);
                if (!merged.txtContent.empty()) {
                    mergedPayloads.emplace(i, std::vector<uint8_t>(merged.txtContent.begin(), merged.txtContent.end()));
                    file.action = FileAction::MergeCheat;
                    result.mergedCount++;
                    continue;
                }
            }
        }

        // Auto-merge BotW ResourceSizeTable (RSTB) transparently when valid
        if (rstb::isRstbPath(file.targetPath)) {
            auto diskBytes = fs::readFile(file.targetPath);
            auto srcBytes = fs::readFile(file.sourcePath);
            std::vector<uint8_t> merged;
            if (!diskBytes.empty() && !srcBytes.empty() && rstb::mergeBytes(diskBytes, srcBytes, merged)) {
                mergedPayloads.emplace(i, std::move(merged));
                file.action = FileAction::MergeRstb;
                result.mergedCount++;
                continue;
            }
        }

        if (policy == ConflictPolicy::Ask) {
            if (result.conflictCount == 0) {
                if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/checkingConflicts"), 0, 0});
                result.errorFile = file.targetPath;
                result.conflictMod = utils::findConflictModName(file.targetPath, static_cast<uint32_t>(srcCrc), allMods, buf.crc, crcBufSize, &token);
                result.errorMsg = brls::getStr("other/installer/modConflict");
            }
            result.conflictCount++;
            if (utils::isCoreTablePath(file.targetPath)) result.coreTableConflictCount++;
        } else if (policy == ConflictPolicy::SkipExisting) {
            file.action = FileAction::SkipConflict;
            ++copiedFiles;
            result.skippedCount++;
            if (result.skippedCount <= kMaxConflictLogLines) appLog::info("Installer", "Kept existing (conflict): " + file.targetPath);
        } else {
            file.action = FileAction::OverwriteConflict;
            result.overwrittenCount++;
            if (result.overwrittenCount <= kMaxConflictLogLines) appLog::info("Installer", "Overwrote with backup: " + file.targetPath);
        }
    }

    if (policy == ConflictPolicy::Ask && result.conflictCount > 0) {
        appLog::info("Installer", "Conflict for '" + mod.displayName + "': " + std::to_string(result.conflictCount) +
                                      " file(s), owner='" + result.conflictMod + "', first=" + result.errorFile);
        return result;
    }

    conflictBackup::InstallBackupSession backupSession;
    backupSession.init(tid, mod.dirName);
    for (const auto& file : scan.files) {
        if (file.action == FileAction::SkipConflict && !file.targetPath.empty()) {
            backupSession.recordSkipped(file.targetPath);
        }
    }

    // 创建目录
    if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/buildingDirs"), 0, 0});

    for (auto& targetDir : scan.dirs) specialRules.applyDirectory(targetDir);

    utils::CreateDirsResult dirResult = utils::createDirs(scan.dirs);
    std::vector<std::string> writtenFiles;

    if (!dirResult.success) {
        backupSession.rollback();
        utils::rollback(writtenFiles, scan.dirs, progressCb);
        result.errorFile = dirResult.errorPath;
        result.errorMsg = dirResult.errorMsg;
        return result;
    }

    bool cancelled = false;
    bool failed = false;
    std::vector<std::string> sessionIpsPaths;
    // Build ids already covered by a ready-made Atmosphere IPS (see installZip): skip pchtxt copies of the same patch
    std::vector<std::string> shippedIpsBuildIds;
    for (const auto& f : scan.files) {
        if (utils::isExefsBuildIdIps(f.sourcePath)) shippedIpsBuildIds.push_back(utils::ipsBuildIdFromPath(f.sourcePath));
    }

    // 小文件聚合缓存（直接使用 buf.io，零动态分配）
    struct CachedEntry {
        std::string targetPath;
        size_t offset;
        size_t size;
        bool isBackedUp;
    };
    std::vector<CachedEntry> cache;
    size_t cacheSize = 0;

    // 将缓存中的小文件批量写盘
    auto flushCache = [&]() -> bool {
        for (auto& entry : cache) {
            if (token.stop_requested()) {
                cancelled = true;
                return false;
            }
            uint32_t rc = fs::writeFile(entry.targetPath, static_cast<char*>(buf.io) + entry.offset, entry.size);
            if (rc != 0) {
                if (!entry.isBackedUp) writtenFiles.push_back(entry.targetPath);
                result.errorFile = entry.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                return false;
            }
            if (!entry.isBackedUp) writtenFiles.push_back(entry.targetPath);
            ++copiedFiles;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, utils::lastSegment(entry.targetPath), 0, 0});
        }
        cache.clear();
        cacheSize = 0;
        return true;
    };

    // Read + Write
    for (int i = 0; i < totalFiles; ++i) {
        if (token.stop_requested()) {
            cancelled = true;
            break;
        }

        const auto& file = scan.files[i];
        if (file.action == FileAction::SkipIdentical || file.action == FileAction::SkipConflict) continue;
        const char* fileName = utils::lastSegment(file.sourcePath);

        // Sanitized Atmosphere cheat .txt (new file on SD)
        if (file.action == FileAction::WriteSanitizedCheat) {
            if (!cache.empty() && !flushCache()) break;

            const auto& payload = mergedPayloads[i];
            uint32_t rc = fs::writeFile(file.targetPath, payload.data(), payload.size());
            if (rc != 0) {
                writtenFiles.push_back(file.targetPath);
                result.errorFile = file.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                break;
            }
            writtenFiles.push_back(file.targetPath);
            if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(file.targetPath)) {
                appLog::info("Installer", "Removed empty/corrupt toggles.txt next to " + file.targetPath);
            }
            appLog::info("Installer", "Installed cheat: " + file.targetPath + " (" + std::to_string(payload.size()) + " B)");
            ++copiedFiles;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, 0});
            continue;
        }

        // Auto-merged BotW RSTB or Atmosphere cheat .txt (backup previous disk file, then write merged payload)
        if (file.action == FileAction::MergeRstb || file.action == FileAction::MergeCheat) {
            if (!cache.empty() && !flushCache()) break;

            if (!backupSession.backupExistingFile(file.targetPath, buf.crc, crcBufSize)) {
                result.errorFile = file.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
                failed = true;
                break;
            }
            const auto& payload = mergedPayloads[i];
            uint32_t rc = fs::writeFile(file.targetPath, payload.data(), payload.size());
            if (rc != 0) {
                result.errorFile = file.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                failed = true;
                break;
            }
            if (file.action == FileAction::MergeCheat) {
                if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(file.targetPath)) {
                    appLog::info("Installer", "Removed empty/corrupt toggles.txt next to " + file.targetPath);
                }
                appLog::info("Installer", "Merged cheat: " + file.targetPath + " (" + std::to_string(payload.size()) + " B)");
            } else {
                appLog::info("Installer", "Merged RSTB: " + file.targetPath + " (" + std::to_string(payload.size()) + " B)");
            }
            ++copiedFiles;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, 0});
            continue;
        }

        // pchtxt → 转换为 IPS 写入
        if (file.targetPath.empty()) {

            if (!cache.empty() && !flushCache()) break;

            if (progressCb) progressCb({false, copiedFiles + 1, totalFiles, fileName, 0, file.size});

            fs::FileReader reader;
            size_t bytesRead = 0;
            if (reader.open(file.sourcePath) != 0 || (bytesRead = reader.read(buf.io, ioBufSize)) == 0) {
                result.errorFile = file.sourcePath;
                result.errorMsg = brls::getStr("other/installer/readPchtxtFailed");
                failed = true;
                break;
            }

            auto pchtxt = utils::isExefsBuildIdIps(file.sourcePath)
                              ? utils::writeIpsPatch(buf.io, bytesRead, fileName, mod.dirName, gameDirName, sessionIpsPaths)
                              : utils::writePchtxt(buf.io, bytesRead, mod.dirName, gameDirName, sessionIpsPaths, &shippedIpsBuildIds);
            for (const auto& p : pchtxt.newIpsPaths) writtenFiles.push_back(p);
            if (!pchtxt.ipsDir.empty() &&
                std::find(scan.dirs.begin(), scan.dirs.end(), pchtxt.ipsDir) == scan.dirs.end()) {
                scan.dirs.push_back(pchtxt.ipsDir);
            }
            if (!pchtxt.success) {
                result.errorFile = pchtxt.ipsDir.empty() ? file.sourcePath : pchtxt.ipsDir;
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

        bool isOverwrite = (file.action == FileAction::OverwriteConflict);
        if (isOverwrite) {
            if (!backupSession.backupExistingFile(file.targetPath, buf.crc, crcBufSize)) {
                result.errorFile = file.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
                failed = true;
                break;
            }
        }

        // 普通文件 — 小文件聚合缓存
        if (file.size <= smallFileThreshold) {
            if (cacheSize + static_cast<size_t>(file.size) > cacheMemLimit) {
                if (!flushCache()) break;
            }

            fs::FileReader reader;
            uint32_t openRc = reader.open(file.sourcePath, file.size);
            if (openRc != 0) {
                result.errorFile = file.sourcePath;
                result.errorMsg = brls::getStr("other/installer/readSourceFailed", format::resultHex(openRc));
                failed = true;
                break;
            }

            size_t bytesRead = reader.read(static_cast<char*>(buf.io) + cacheSize, static_cast<size_t>(file.size));
            if (bytesRead != static_cast<size_t>(file.size)) {
                result.errorFile = file.sourcePath;
                result.errorMsg = brls::getStr("other/installer/readSourceFailedNoCode");
                failed = true;
                break;
            }

            cache.push_back({file.targetPath, cacheSize, bytesRead, isOverwrite});
            cacheSize += bytesRead;
            if (progressCb) progressCb({false, copiedFiles, totalFiles, brls::getStr("other/installer/aggregatingFiles"), static_cast<int64_t>(cacheSize), static_cast<int64_t>(cacheMemLimit)});
            continue;
        }

        // 普通文件 — 大文件：先清空缓存，再流式复制
        if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, 0, file.size});

        if (!cache.empty()) {
            if (!flushCache()) break;
        }

        fs::FileReader reader;
        uint32_t openRc = reader.open(file.sourcePath, file.size);
        if (openRc != 0) {
            result.errorFile = file.sourcePath;
            result.errorMsg = brls::getStr("other/installer/readSourceFailed", format::resultHex(openRc));
            failed = true;
            break;
        }

        fs::FileWriter writer;
        uint32_t rc = writer.open(file.targetPath, file.size);
        if (rc != 0) {
            result.errorFile = file.targetPath;
            result.errorMsg = brls::getStr("other/installer/createFileFailed", format::resultHex(rc));
            failed = true;
            break;
        }

        int64_t written = 0;
        bool writeError = false;
        size_t bytesRead;

        while ((bytesRead = reader.read(buf.io, ioBufSize)) > 0) {
            if (token.stop_requested()) {
                cancelled = true;
                break;
            }

            rc = writer.write(buf.io, bytesRead);
            if (rc != 0) {
                result.errorFile = file.targetPath;
                result.errorMsg = brls::getStr("other/installer/writeFailed", format::resultHex(rc));
                writeError = true;
                break;
            }

            written += static_cast<int64_t>(bytesRead);
            if (progressCb) progressCb({false, copiedFiles, totalFiles, fileName, written, file.size});
        }

        // The target was created at full size: a read error would leave it padded with zeros
        if (!writeError && !cancelled && written != file.size) {
            result.errorFile = file.sourcePath;
            result.errorMsg = brls::getStr("other/installer/readSourceFailedNoCode");
            writeError = true;
        }

        if (writeError || cancelled) {
            if (!isOverwrite) writtenFiles.push_back(file.targetPath);
            if (writeError) failed = true;
            break;
        }

        ++copiedFiles;
        if (!isOverwrite) writtenFiles.push_back(file.targetPath);
    }

    if (!failed && !cancelled) {
        flushCache();
    }

    // 失败/取消 → 回滚（先恢复备份文件，再清理新建文件与空目录）
    // Without the manifest, uninstalling could never give the replaced files back: undo the install instead
    if (!failed && !cancelled && !backupSession.commit()) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/writeFailed", "BACKUP");
        failed = true;
    }
    if (failed || cancelled) {
        backupSession.rollback();
        utils::rollback(writtenFiles, scan.dirs, progressCb);
        return result;
    }

    fs::deleteFile(contentsPath + "/" + tid + "/romfs_metadata.bin");
    refCount.save();
    specialRules.save();
    appLog::info("Installer", "Installed dir mod '" + mod.dirName + "' (files=" + std::to_string(totalFiles) +
        " merged=" + std::to_string(result.mergedCount) +
        " skipped=" + std::to_string(result.skippedCount) +
        " overwritten=" + std::to_string(result.overwrittenCount) + ")");
    result.success = true;
    return result;
}

UninstallResult uninstallDir(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, std::function<void(const Progress&)> progressCb) {

    if (progressCb) progressCb({false, 0, 0, brls::getStr("other/installer/scanningFiles"), 0, 0});

    UninstallResult result{};
    std::string tid = format::appIdHex(game.appId);
    std::string gameDirName = format::gameDirName(game.dirPath);
    fs::deleteFile(contentsPath + "/" + tid + "/romfs_metadata.bin");

    // Must mirror the install scan (dot entries are never installed, so they must never be deleted either)
    auto scan = scanDirMod(mod.path, tid, true, progressCb, {});

    if (!scan.success) {
        result.errorFile = scan.errorPath;
        result.errorMsg = scan.errorMsg;
        return result;
    }

    SpecialModUninstallRules specialRules;
    if (!specialRules.init(modGameType, mod, game, tid)) {
        result.errorFile = mod.path;
        result.errorMsg = brls::getStr("other/installer/specialUninstallRulesInitFailed");
        return result;
    }

    for (auto& targetDir : scan.dirs) specialRules.applyDirectory(targetDir);

    int totalFiles = static_cast<int>(scan.files.size());

    ModFileRefCount refCount;
    refCount.load(game.dirPath + config::refCountFile);

    conflictBackup::UninstallBackupSession backupSession;
    backupSession.load(tid, mod.dirName);

    for (int i = 0; i < totalFiles; ++i) {
        const auto& file = scan.files[i];
        const char* fileName = utils::lastSegment(file.sourcePath);

        if (file.targetPath.empty()) {
            if (progressCb) progressCb({false, i + 1, totalFiles, fileName, 0, 0});
            utils::removePchtxt(mod.dirName, gameDirName);
            // Builds before v1.2.2 copied emulator-layout IPS into contents/<TID>/exefs, where it was never applied
            if (file.sourcePath.size() > mod.path.size() && utils::isExefsBuildIdIps(file.sourcePath)) {
                std::string legacy = utils::buildTargetPath(file.sourcePath.substr(mod.path.size() + 1), tid);
                if (!legacy.empty() && fs::fileExists(legacy)) fs::deleteFile(legacy);
            }
            continue;
        }

        if (progressCb) progressCb({false, i + 1, totalFiles, fileName, 0, 0});
        std::string targetPath = file.targetPath;
        if (!specialRules.apply(targetPath)) {
            result.errorFile = targetPath;
            result.errorMsg = brls::getStr("other/installer/specialUninstallRulesApplyFailed");
            return result;
        }
        backupSession.handleFile(targetPath, refCount);
        if (cheatSanitizer::isAtmosphereCheatTxtPath(targetPath)) {
            if (cheatSanitizer::cleanupBrokenTogglesForCheatPath(targetPath)) {
                appLog::info("Installer", "Removed empty/corrupt toggles.txt during uninstall: " + targetPath);
            }
        }
    }

    for (int i = static_cast<int>(scan.dirs.size()) - 1; i >= 0; --i) {
        fs::deleteEmptyDir(scan.dirs[i]);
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
