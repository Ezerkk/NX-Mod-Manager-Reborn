/**
 * ModInstaller - 共享工具函数实现
 */

#include "core/modInstaller/utils.hpp"
#include "common/config.hpp"
#include "utils/fsHelper.hpp"
#include "utils/zipReader.hpp"
#include "utils/crc32.hpp"
#include "utils/pchtxtConverter.hpp"
#include "utils/appLog.hpp"
#include <cctype>
#include <cstring>
#include "utils/format.hpp"
#include <algorithm>
#include <borealis/core/i18n.hpp>

namespace {
// 获取 mod 源目录内的原始目录与文件列表（相对路径）。目录安装和 ZIP 安装
// 最终转换成同一种 RawModPaths，后续策略不需要知道数据来自哪种载体。
struct RawModPaths {
    std::vector<std::string> dirs;
    std::vector<std::string> files;
};

RawModPaths collectRawPaths(const ModInfo& mod) {
    RawModPaths result;
    if (mod.isZip) {
        // ZIP 文件列表不能只扫描目录，否则 NRO IPS 无法确认目录中存在合法 .ips 文件。
        std::string zipPath = ModInstaller::utils::getZipModFilePath(mod.path);
        if (zipPath.empty()) return result;
        ZipReader zip(zipPath);
        if (!zip.isOpen()) return result;
        result.dirs = zip.dirs();
        for (const auto& entry : zip.files()) result.files.push_back(entry.path);
        return result;
    }

    std::vector<std::string> stack;
    stack.push_back(mod.path);
    size_t baseLen = mod.path.size();

    while (!stack.empty()) {
        // 使用显式栈遍历普通目录，避免递归深度受模组目录层级影响。
        std::string cur = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;

        std::vector<fs::DirEntry> batch;
        while (true) {
            if (reader.read(batch) != 0) break;
            if (batch.empty()) break;
            for (auto& e : batch) {
                std::string full = cur + "/" + e.name;
                if (e.isFile) {
                    result.files.push_back(full.substr(baseLen + 1));
                    continue;
                }
                result.dirs.push_back(full.substr(baseLen + 1));
                stack.push_back(std::move(full));
            }
        }
    }
    return result;
}
} // namespace

namespace ModInstaller::utils {

// ============================================================================
// 工具函数
// ============================================================================

const char* lastSegment(const std::string& path) {
    size_t pos = path.rfind('/');
    return (pos == std::string::npos) ? path.c_str() : path.c_str() + pos + 1;
}

bool endsWith(const std::string& str, const std::string& suffix) {
    return str.size() >= suffix.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool hasDotPathSegment(const std::string& path) {
    if (!path.empty() && path[0] == '.') return true;

    for (size_t i = 0; i + 1 < path.size(); ++i) {
        if (path[i] == '/' && path[i + 1] == '.') return true;
    }

    return false;
}

size_t findKeywordPos(const std::string& path) {
    // 保留原 utils API，实际识别逻辑集中到策略注册表，避免各扫描流程维护不同关键词列表。
    return targets::findKeywordPos(path);
}

std::vector<std::string> buildTargetDirs(const std::vector<std::string>& dirs, const std::string& tid, bool skipDotEntries) {
    std::vector<std::string> filtered;
    filtered.reserve(dirs.size());
    for (const auto& dir : dirs) {
        if (!skipDotEntries || !hasDotPathSegment(dir)) filtered.push_back(dir);
    }
    // 隐藏目录过滤仍由旧 API 控制，路径映射和 NRO IPS 层级校验交给策略。
    return targets::buildTargetDirs(filtered, tid);
}

std::string buildTargetPath(const std::string& path, const std::string& tid) {
    return targets::buildTargetPath(path, tid);
}

CreateDirsResult createDirs(const std::vector<std::string>& dirs) {
    CreateDirsResult result;
    for (const auto& dir : dirs) {
        uint32_t rc = fs::createDir(dir);
        if (rc != 0 && fs::ensureDir(dir)) {
            rc = 0;
        }
        if (rc != 0) {
            result.success = false;
            result.errorPath = dir;
            result.errorMsg = brls::getStr("other/installer/createDirFailed", format::resultHex(rc));
            break;
        }
    }
    return result;
}

std::string getZipModFilePath(const std::string& modDir) {
    auto zipFiles = fs::listSubFiles(modDir, config::modFileExts);
    if (zipFiles.empty()) return {};
    return modDir + "/" + zipFiles[0];
}

void rollback(const std::vector<std::string>& createdFiles, const std::vector<std::string>& createdDirs, std::function<void(const Progress&)>& progressCb) {

    int total = static_cast<int>(createdFiles.size() + createdDirs.size());
    int seq = 0;

    for (const auto& file : createdFiles) {
        if (progressCb) progressCb({true, ++seq, total, lastSegment(file), 0, 0});
        fs::deleteFile(file);
    }

    for (int i = static_cast<int>(createdDirs.size()) - 1; i >= 0; --i) {
        if (progressCb) progressCb({true, ++seq, total, lastSegment(createdDirs[i]), 0, 0});
        fs::deleteEmptyDir(createdDirs[i]);
    }
}

std::string ipsBuildIdFromPath(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    if (name.size() < 4 + 16 || name.size() > 4 + 64) return {};
    std::string ext = name.substr(name.size() - 4);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".ips") return {};
    std::string stem = name.substr(0, name.size() - 4);
    for (char& c : stem) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return stem;
}

bool buildIdsMatch(const std::string& a, const std::string& b) {
    size_t n = std::min(a.size(), b.size());
    if (n < 16) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

bool containsBuildId(const std::vector<std::string>& ids, const std::string& buildId) {
    return std::any_of(ids.begin(), ids.end(), [&](const std::string& id) { return buildIdsMatch(id, buildId); });
}

PchtxtWriteResult writePchtxt(const void* data, size_t len, const std::string& modDirName, const std::string& gameDirName, std::vector<std::string>& sessionIpsPaths,
                              const std::vector<std::string>* skipBuildIds) {
    PchtxtWriteResult r;

    auto ips = PchtxtConverter::convert(data, len);
    if (!ips.success) {
        r.errorMsg = brls::getStr("other/installer/pchtxtConvertFailed", ips.errorMsg);
        return r;
    }
    r.skippedLines = ips.skippedLines;

    std::vector<const PchtxtConverter::Module*> modules;
    for (const auto& module : ips.modules) {
        if (skipBuildIds && containsBuildId(*skipBuildIds, module.nsobid)) {
            appLog::info("Installer", "pchtxt build " + module.nsobid + " skipped: the mod already ships an Atmosphere IPS for it");
            continue;
        }
        modules.push_back(&module);
    }
    if (modules.empty()) {
        r.success = true;
        return r;
    }

    r.ipsDir = atmospherePath + "/exefs_patches/" + modDirName + "_" + gameDirName;
    if (!fs::ensureDir(r.ipsDir)) {
        r.errorMsg = brls::getStr("other/installer/pchtxtCreateDirFailed");
        return r;
    }

    for (const auto* modulePtr : modules) {
        const auto& module = *modulePtr;
        std::string ipsPath = r.ipsDir + "/" + module.nsobid + ".ips";
        if (r.ipsPath.empty()) r.ipsPath = ipsPath;

        // Several .pchtxt files of the same mod may patch the same executable build
        // (e.g. "60fps.pchtxt" + "resolution.pchtxt"): merge them instead of keeping only the last one.
        const std::vector<uint8_t>* payload = &module.ipsData;
        std::vector<uint8_t> merged;
        bool alreadyWritten = std::find(sessionIpsPaths.begin(), sessionIpsPaths.end(), ipsPath) != sessionIpsPaths.end();
        if (alreadyWritten) {
            auto existing = fs::readFile(ipsPath);
            if (PchtxtConverter::mergeIps32(existing, module.ipsData, merged)) payload = &merged;
        }

        uint32_t rc = fs::writeFile(ipsPath, payload->data(), payload->size());
        if (rc != 0) {
            if (!alreadyWritten) r.newIpsPaths.push_back(ipsPath);
            r.errorMsg = brls::getStr("other/installer/writeIpsFailed", format::resultHex(rc));
            return r;
        }
        if (!alreadyWritten) {
            sessionIpsPaths.push_back(ipsPath);
            r.newIpsPaths.push_back(ipsPath);
        }
    }

    r.success = true;
    return r;
}

bool isExefsBuildIdIps(const std::string& relPath) {
    std::string p = relPath;
    std::replace(p.begin(), p.end(), '\\', '/');
    size_t slash = p.rfind('/');
    if (slash == std::string::npos) return false;
    std::string name = p.substr(slash + 1);
    if (name.size() < 4 + 16 || name.size() > 4 + 64) return false;
    std::string ext = name.substr(name.size() - 4);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".ips") return false;
    for (size_t i = 0; i + 4 < name.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    }
    size_t parentStart = (slash == 0) ? 0 : p.rfind('/', slash - 1);
    parentStart = (parentStart == std::string::npos) ? 0 : parentStart + 1;
    std::string parent = p.substr(parentStart, slash - parentStart);
    for (char& c : parent) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return parent == "exefs";
}

bool isCoreTablePath(const std::string& targetPath) {
    std::string p = targetPath;
    for (char& c : p) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static constexpr const char* kTables[] = {
        // Tears of the Kingdom
        "/romfs/rsdb/", "/romfs/mals/", "/romfs/gamedata/gamedatalist.", "/romfs/slink2/", "/romfs/sound/resourcelistpack/",
        // Breath of the Wild
        "/romfs/actor/actorinfo.product.sbyml", "/romfs/pack/bootup.pack", "/romfs/pack/bootup_",
    };
    for (const char* t : kTables) {
        if (p.find(t) != std::string::npos) return true;
    }
    return false;
}

bool isPatchSourceFile(const std::string& relPath) {
    if (relPath.size() >= 7) {
        std::string ext = relPath.substr(relPath.size() - 7);
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".pchtxt") return true;
    }
    return isExefsBuildIdIps(relPath);
}

namespace {

/** @brief Concatenates two classic IPS ("PATCH" ... "EOF") patches; false if either is malformed or truncated-EOF */
bool mergeClassicIps(const std::vector<uint8_t>& base, const std::vector<uint8_t>& extra, std::vector<uint8_t>& out) {
    auto valid = [](const std::vector<uint8_t>& d) {
        return d.size() >= 8 && std::memcmp(d.data(), "PATCH", 5) == 0 && std::memcmp(d.data() + d.size() - 3, "EOF", 3) == 0;
    };
    if (!valid(base) || !valid(extra)) return false;
    out.assign(base.begin(), base.end() - 3);
    out.insert(out.end(), extra.begin() + 5, extra.end());
    return true;
}

} // namespace

PchtxtWriteResult writeIpsPatch(const void* data, size_t len, const std::string& fileName, const std::string& modDirName, const std::string& gameDirName, std::vector<std::string>& sessionIpsPaths) {
    PchtxtWriteResult r;
    const auto* bytes = static_cast<const uint8_t*>(data);
    bool isIps32 = len >= 9 && std::memcmp(bytes, "IPS32", 5) == 0;
    bool isIps = len >= 8 && std::memcmp(bytes, "PATCH", 5) == 0;
    if (!isIps32 && !isIps) {
        r.errorMsg = brls::getStr("other/installer/pchtxtConvertFailed", "invalid IPS header: " + fileName);
        return r;
    }

    r.ipsDir = atmospherePath + "/exefs_patches/" + modDirName + "_" + gameDirName;
    if (!fs::ensureDir(r.ipsDir)) {
        r.errorMsg = brls::getStr("other/installer/pchtxtCreateDirFailed");
        return r;
    }

    std::string stem = fileName.substr(0, fileName.size() - 4);
    for (char& c : stem) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string ipsPath = r.ipsDir + "/" + stem + ".ips";
    r.ipsPath = ipsPath;

    std::vector<uint8_t> incoming(bytes, bytes + len);
    const std::vector<uint8_t>* payload = &incoming;
    std::vector<uint8_t> merged;
    bool alreadyWritten = std::find(sessionIpsPaths.begin(), sessionIpsPaths.end(), ipsPath) != sessionIpsPaths.end();
    if (alreadyWritten) {
        auto existing = fs::readFile(ipsPath);
        bool ok = isIps32 ? PchtxtConverter::mergeIps32(existing, incoming, merged) : mergeClassicIps(existing, incoming, merged);
        if (ok) payload = &merged;
        else appLog::warn("Installer", "Could not merge two patches for build " + stem + "; the last one wins");
    }

    uint32_t rc = fs::writeFile(ipsPath, payload->data(), payload->size());
    if (!alreadyWritten) {
        sessionIpsPaths.push_back(ipsPath);
        r.newIpsPaths.push_back(ipsPath);
    }
    if (rc != 0) {
        r.errorMsg = brls::getStr("other/installer/writeIpsFailed", format::resultHex(rc));
        return r;
    }
    appLog::info("Installer", "Installed exefs patch " + fileName + " -> " + ipsPath);
    r.success = true;
    return r;
}

void removePchtxt(const std::string& modDirName, const std::string& gameDirName) {
    std::string ipsDir = atmospherePath + "/exefs_patches/" + modDirName + "_" + gameDirName;
    fs::removeDirAll(ipsDir);
}

std::string findConflictModName(const std::string& targetPath, uint32_t conflictCrc, const std::vector<ModInfo>& allMods, void* crcBuf, size_t crcBufLen, std::stop_token* token) {

    size_t kwPos = findKeywordPos(targetPath);
    if (kwPos == std::string::npos) return {};

    std::string relFile = targetPath.substr(kwPos);
    bool isRomfsBin = (relFile == "romfs.bin");

    std::string relDir, fileName;
    if (!isRomfsBin) {
        size_t lastSlash = relFile.rfind('/');
        if (lastSlash == std::string::npos) return {};
        relDir = relFile.substr(0, lastSlash);
        fileName = relFile.substr(lastSlash + 1);
    }

    for (const auto& mod : allMods) {
        if (token && token->stop_requested()) return {};
        if (!mod.isInstalled) continue;

        if (mod.isZip) {
            std::string zipPath = getZipModFilePath(mod.path);
            if (zipPath.empty()) continue;
            ZipReader zip(zipPath);
            if (!zip.isOpen()) continue;

            for (const auto& entry : zip.files()) {
                size_t pos = findKeywordPos(entry.path);
                if (pos == std::string::npos) continue;
                if (entry.path.substr(pos) == relFile && entry.crc32 != conflictCrc) return mod.displayName;
            }
            continue;
        }

        std::vector<std::string> dirStack;
        dirStack.push_back(mod.path);

        while (!dirStack.empty()) {
            if (token && token->stop_requested()) return {};
            std::string curPath = std::move(dirStack.back());
            dirStack.pop_back();

            fs::DirReader reader;
            if (reader.open(curPath) != 0) continue;

            if (isRomfsBin) {
                std::string candidate = curPath + "/romfs.bin";
                int64_t srcCrc = crc::fromFile(candidate.c_str(), crcBuf, crcBufLen, token);
                if (srcCrc >= 0 && static_cast<uint32_t>(srcCrc) != conflictCrc) {
                    return mod.displayName;
                }
            }

            std::vector<fs::DirEntry> batch;
            while (true) {
                if (reader.read(batch) != 0) break;
                if (batch.empty()) break;

                for (auto& e : batch) {
                    if (e.isFile) continue;
                    std::string fullPath = curPath + "/" + e.name;

                    if (!isRomfsBin) {
                        std::string rel = fullPath.substr(mod.path.size() + 1);
                        size_t pos = findKeywordPos(rel);
                        if (pos != std::string::npos && rel.substr(pos) == relDir) {
                            std::string sourceFile = fullPath + "/" + fileName;
                            int64_t srcCrc = crc::fromFile(sourceFile.c_str(), crcBuf, crcBufLen, token);
                            if (srcCrc >= 0 && static_cast<uint32_t>(srcCrc) != conflictCrc) {
                                return mod.displayName;
                            }
                        }
                    }

                    dirStack.push_back(std::move(fullPath));
                }
            }
        }
    }

    return brls::getStr("other/installer/unknownMod");
}

std::vector<targets::ManagedTarget> collectManagedTargets(const ModInfo& mod, const GameInfo& game) {
    // 先完整收集目录和文件，再统一调用策略层；同一模组的 contents 与 nro_patches
    // 会因此返回两个目标，并由上层作为一个模组管理。
    RawModPaths sourcePaths = collectRawPaths(mod);
    return targets::collectManagedTargets(sourcePaths.dirs, sourcePaths.files, format::appIdHex(game.appId));
}

} // namespace ModInstaller::utils
