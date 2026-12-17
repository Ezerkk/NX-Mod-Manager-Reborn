/**
 * ArchiveExtractor - Streaming universal archive extractor (.zip, .rar, .7z, .tar.*)
 *
 * Clean-room GPL-2.0 implementation built on libarchive with strict RAM bounds
 * (64 KB streaming chunks), Zip-Slip traversal rejection, FAT32 path sanitization,
 * and automatic cleanup on cancellation or error.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace archiveExtractor {

/** @brief Result of extracting an archive to disk */
struct ExtractResult {
    bool success = false;
    bool cancelled = false;
    int extractedFiles = 0;
    std::string error;
};

/** @brief Progress callback: percentage [0..100], extracted file count, current entry name */
using ExtractProgressCallback = std::function<void(float percent, int extractedFiles, const std::string& entryName)>;

/**
 * @brief Extract any libarchive-supported archive (.zip, .rar, .7z, .tar.*) into destDir
 * @param archivePath Source archive file path on SD card
 * @param destDir Destination directory (created if needed, removed on cancel/error)
 * @param progress Optional progress callback
 * @param token Cancellation token
 */
ExtractResult extractToDir(
    const std::string& archivePath,
    const std::string& destDir,
    ExtractProgressCallback progress = {},
    std::stop_token token = {});

/**
 * @brief Extract a multi-volume archive (e.g. .part01.rar, .part02.rar, ...) into destDir
 */
ExtractResult extractMultiVolumeToDir(
    const std::vector<std::string>& archivePaths,
    const std::string& destDir,
    ExtractProgressCallback progress = {},
    std::stop_token token = {});

/**
 * @brief Check whether a .zip archive is directly installable via miniz (ZipReader)
 *        without needing libarchive extraction/path-sanitization.
 */
bool isZipReadyForDirectInstall(const std::string& zipPath, const std::string& gameTid);

/**
 * @brief Normalize extracted mod directory structures when needed (e.g. wrapping bare
 *        Super Smash Bros. Ultimate ARCropolis mods into ultimate/mods/<modDirName>/),
 *        expanding nested archives and resolving colliding variants automatically.
 * @param gameVersionHint Installed game version (e.g. "1.6.0"), used to prefer matching variants
 * @return true if the directory contains a recognized installable mod structure
 */
bool normalizeExtractedModDir(
    const std::string& extractDir,
    const std::string& gameTid,
    const std::string& modDirName,
    const std::string& gameVersionHint = {});

/** @brief One alternative inside an extracted archive (e.g. "For 1.6.0" vs "For 1.9.0") */
struct VariantOption {
    std::string label;     // Display name (folder name, or localized "main folder" for the base layout)
    std::string relPath;   // Folder relative to VariantChoice::parentRel; empty = base layout (romfs/, exefs/...)
    int fileCount = 0;     // Installable files in this option
    bool recommended = false;
};

/** @brief A group of mutually exclusive variants found in an extracted archive */
struct VariantChoice {
    std::string parentRel;                   // Folder (relative to extractDir) holding the variants
    std::vector<std::string> structuralDirs; // romfs/, exefs/... siblings that form the base option
    bool hasBase = false;                    // options[0] is the base layout
    size_t recommendedIndex = 0;
    std::vector<VariantOption> options;      // Always >= 2 entries when found
};

/**
 * @brief Detect folders that install the SAME files (alternative versions of one mod).
 * @return true when the user must pick one option (out.options.size() >= 2)
 */
bool findVariantChoice(const std::string& extractDir, const std::string& gameTid,
                       const std::string& gameVersionHint, VariantChoice& out);

/** @brief Keep options[index] and delete the other colliding variants (non-colliding add-ons stay) */
bool applyVariantChoice(const std::string& extractDir, const std::string& gameTid,
                        const VariantChoice& choice, size_t index);

/**
 * @brief When an extracted mod has no installable files but contains archives (.zip/.rar/.7z,
 *        multi-part RAR included), extract them in place (up to two nesting levels).
 * @return Number of nested archives expanded
 */
int expandNestedArchives(const std::string& extractDir, std::stop_token token = {});

/**
 * @brief Compare version numbers mentioned in free text ("For 1.6", "v1.9.0") with the local game version.
 * @return 1 = mentions the local version, -1 = mentions only other versions, 0 = no version / unknown local
 */
int versionAffinity(const std::string& text, const std::string& localVersion);

} // namespace archiveExtractor
