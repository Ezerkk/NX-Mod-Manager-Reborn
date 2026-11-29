/**
 * ArchiveExtractor - Clean-room streaming libarchive extraction implementation (GPL-2.0)
 *
 * Zero C++ exceptions, RAII handle cleanup, 64 KB fixed chunk buffer for Switch
 * Applet Mode RAM safety.
 */

#include "utils/archiveExtractor.hpp"
#include "core/modInstaller/targetStrategy.hpp"
#include "utils/fsHelper.hpp"
#include "utils/textClean.hpp"
#include "utils/zipReader.hpp"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <borealis/core/i18n.hpp>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

namespace archiveExtractor {

namespace {

constexpr size_t EXTRACT_CHUNK_BYTES = 64 * 1024;
constexpr const char* SMASH_ULTIMATE_TID = "01006A800016E000";

struct ArchiveReadGuard {
    struct archive* ptr = nullptr;
    ArchiveReadGuard() : ptr(archive_read_new()) {}
    ~ArchiveReadGuard() {
        if (ptr) archive_read_free(ptr);
    }
    ArchiveReadGuard(const ArchiveReadGuard&) = delete;
    ArchiveReadGuard& operator=(const ArchiveReadGuard&) = delete;
};

struct FileCloseGuard {
    std::FILE* fp = nullptr;
    explicit FileCloseGuard(std::FILE* f) : fp(f) {}
    ~FileCloseGuard() {
        if (fp) std::fclose(fp);
    }
    FileCloseGuard(const FileCloseGuard&) = delete;
    FileCloseGuard& operator=(const FileCloseGuard&) = delete;
};

std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (str.size() < suffix.size()) return false;
    size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool isArcropolisMarker(const std::string& entryName) {
    std::string lower = toLowerCopy(entryName);
    return lower == "fighter" || lower == "stage" || lower == "ui" ||
           lower == "sound" || lower == "effect" || lower == "camera" ||
           lower == "assist" || lower == "item" || lower == "pokemon" ||
           lower == "prebuilt" || lower == "stream;" ||
           lower == "config.json" || lower == "info.toml";
}

bool dirHasInstallableStructure(const std::string& rootDir, const std::string& gameTid) {
    std::vector<std::string> stack;
    stack.push_back(rootDir);
    const size_t baseLen = rootDir.size();

    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;

        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& entry : batch) {
                if (!entry.name.empty() && entry.name[0] == '.') continue;
                std::string full = cur + "/" + entry.name;
                std::string rel = full.substr(baseLen + 1);

                if (!entry.isFile) {
                    stack.push_back(std::move(full));
                    continue;
                }

                if (endsWithIgnoreCase(rel, ".pchtxt")) return true;
                if (!ModInstaller::targets::buildTargetPath(rel, gameTid).empty()) return true;
            }
        }
    }
    return false;
}

} // namespace

ExtractResult extractToDir(
    const std::string& archivePath,
    const std::string& destDir,
    ExtractProgressCallback progress,
    std::stop_token token) {

    ExtractResult result;

    int64_t totalArchiveBytes = fs::getFileSize(archivePath);
    if (totalArchiveBytes <= 0) {
        result.error = brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    ArchiveReadGuard guard;
    if (!guard.ptr) {
        result.error = brls::getStr("other/installer/memAllocFailed");
        return result;
    }

    archive_read_support_filter_all(guard.ptr);
    archive_read_support_format_all(guard.ptr);

    if (archive_read_open_filename(guard.ptr, archivePath.c_str(), EXTRACT_CHUNK_BYTES) != ARCHIVE_OK) {
        const char* errStr = archive_error_string(guard.ptr);
        result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    fs::removeDirAll(destDir);
    if (!fs::ensureDir(destDir)) {
        result.error = brls::getStr("other/installer/zipExtractFailed");
        return result;
    }

    std::vector<uint8_t> chunkBuf(EXTRACT_CHUNK_BYTES);
    struct archive_entry* entry = nullptr;

    while (true) {
        if (token.stop_requested()) {
            result.cancelled = true;
            fs::removeDirAll(destDir);
            return result;
        }

        int rc = archive_read_next_header(guard.ptr, &entry);
        if (rc == ARCHIVE_EOF) break;
        if (rc < ARCHIVE_WARN) {
            const char* errStr = archive_error_string(guard.ptr);
            result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipExtractFailed");
            fs::removeDirAll(destDir);
            return result;
        }

        const char* rawPath = archive_entry_pathname(entry);
        if (!rawPath || !*rawPath) {
            archive_read_data_skip(guard.ptr);
            continue;
        }

        if (archive_entry_symlink(entry) != nullptr || archive_entry_hardlink(entry) != nullptr) {
            // Skip symlinks and hardlinks for security
            archive_read_data_skip(guard.ptr);
            continue;
        }

        mode_t entryType = archive_entry_filetype(entry);
        if (entryType != 0 && entryType != AE_IFREG && entryType != AE_IFDIR) {
            // Skip FIFOs, sockets, and device nodes
            archive_read_data_skip(guard.ptr);
            continue;
        }

        size_t rawLen = std::strlen(rawPath);
        bool isDir = (entryType == AE_IFDIR) || (rawLen > 0 && (rawPath[rawLen - 1] == '/' || rawPath[rawLen - 1] == '\\'));

        std::string safeRel;
        if (!textClean::sanitizeArchiveRelPath(rawPath, safeRel)) {
            archive_read_data_skip(guard.ptr);
            continue;
        }

        std::string fullPath = destDir + "/" + safeRel;
        if (fullPath.size() >= static_cast<size_t>(FsPath::MAX_LEN - 4)) {
            archive_read_data_skip(guard.ptr);
            continue;
        }

        if (isDir) {
            fs::ensureDir(fullPath);
            continue;
        }

        auto slashPos = fullPath.rfind('/');
        if (slashPos != std::string::npos && slashPos > 0) {
            if (!fs::ensureDir(fullPath.substr(0, slashPos))) {
                result.error = brls::getStr("other/installer/zipExtractFailed");
                fs::removeDirAll(destDir);
                return result;
            }
        }

        {
            FileCloseGuard outFile(std::fopen(fullPath.c_str(), "wb"));
            if (!outFile.fp) {
                result.error = brls::getStr("other/installer/zipExtractFailed");
                fs::removeDirAll(destDir);
                return result;
            }
            std::setvbuf(outFile.fp, nullptr, _IOFBF, EXTRACT_CHUNK_BYTES);

            while (true) {
                if (token.stop_requested()) {
                    result.cancelled = true;
                    break;
                }

                la_ssize_t nread = archive_read_data(guard.ptr, chunkBuf.data(), chunkBuf.size());
                if (nread == 0) break;
                if (nread < 0) {
                    const char* errStr = archive_error_string(guard.ptr);
                    result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipExtractFailed");
                    break;
                }

                if (std::fwrite(chunkBuf.data(), 1, static_cast<size_t>(nread), outFile.fp) != static_cast<size_t>(nread)) {
                    result.error = brls::getStr("other/installer/zipExtractFailed");
                    break;
                }
            }
        }

        if (result.cancelled || !result.error.empty()) {
            fs::removeDirAll(destDir);
            return result;
        }

        result.extractedFiles++;

        if (progress) {
            la_int64_t consumed = archive_filter_bytes(guard.ptr, -1);
            float pct = totalArchiveBytes > 0
                ? std::min(99.0f, static_cast<float>(consumed) * 100.0f / static_cast<float>(totalArchiveBytes))
                : 0.0f;
            auto slash = safeRel.rfind('/');
            std::string displayName = (slash == std::string::npos) ? safeRel : safeRel.substr(slash + 1);
            progress(pct, result.extractedFiles, displayName);
        }
    }

    if (result.extractedFiles == 0) {
        fs::removeDirAll(destDir);
        result.error = brls::getStr("other/installer/invalidModStructure");
        return result;
    }

    if (progress) progress(100.0f, result.extractedFiles, "");
    result.success = true;
    return result;
}

bool isZipReadyForDirectInstall(const std::string& zipPath, const std::string& gameTid) {
    ZipReader zip(zipPath);
    if (!zip.isOpen() || zip.files().empty()) return false;

    for (const auto& entry : zip.files()) {
        if (endsWithIgnoreCase(entry.path, ".pchtxt")) return true;
        if (!ModInstaller::targets::buildTargetPath(entry.path, gameTid).empty()) return true;
    }
    return false;
}

bool normalizeExtractedModDir(
    const std::string& extractDir,
    const std::string& gameTid,
    const std::string& modDirName) {

    if (dirHasInstallableStructure(extractDir, gameTid)) return true;

    // Optional ARCropolis auto-wrapping exclusively for Super Smash Bros. Ultimate
    std::string upperTid = gameTid;
    std::transform(upperTid.begin(), upperTid.end(), upperTid.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    if (upperTid != SMASH_ULTIMATE_TID) return false;

    // Inspect root or single top-level wrapper folder for ARCropolis markers
    std::string candidateRoot = extractDir;
    std::string folderName = modDirName;

    auto topEntries = fs::listItems(extractDir);
    if (topEntries.size() == 1 && !topEntries[0].isFile) {
        candidateRoot = extractDir + "/" + topEntries[0].name;
        if (!topEntries[0].name.empty()) folderName = topEntries[0].name;
    }

    auto entries = fs::listItems(candidateRoot);
    bool looksLikeArcropolis = false;
    for (const auto& entry : entries) {
        if (isArcropolisMarker(entry.name)) {
            looksLikeArcropolis = true;
            break;
        }
    }
    if (!looksLikeArcropolis) return false;

    std::string cleanFolder = textClean::sanitizeFat32Name(folderName, 64, false, false);
    if (cleanFolder.empty()) cleanFolder = "arcropolis_mod";

    std::string siblingTmp = extractDir + "_arc_stage";
    fs::removeDirAll(siblingTmp);

    if (!fs::moveDir(candidateRoot, siblingTmp)) return false;

    fs::removeDirAll(extractDir);
    std::string modsBase = extractDir + "/ultimate/mods";
    if (!fs::ensureDir(modsBase)) {
        fs::moveDir(siblingTmp, extractDir);
        return false;
    }

    if (!fs::moveDir(siblingTmp, modsBase + "/" + cleanFolder)) {
        fs::removeDirAll(extractDir);
        fs::moveDir(siblingTmp, extractDir);
        return false;
    }

    return true;
}

} // namespace archiveExtractor
