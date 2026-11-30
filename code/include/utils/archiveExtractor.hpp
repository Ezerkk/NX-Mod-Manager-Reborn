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
 *        Super Smash Bros. Ultimate ARCropolis mods into ultimate/mods/<modDirName>/).
 * @return true if the directory contains a recognized installable mod structure
 */
bool normalizeExtractedModDir(
    const std::string& extractDir,
    const std::string& gameTid,
    const std::string& modDirName);

} // namespace archiveExtractor
