/**
 * rstbMerger - Clean-room BotW ResourceSizeTable (.srsizetable / .rsizetable) auto-merger (GPL-2.0)
 *
 * Parses and merges Nintendo Switch (little-endian) and Wii U (big-endian) BotW RSTB files
 * with Yaz0 decompression/compression, zero C++ exceptions, and strict bounds validation.
 * Merging takes max(existingSize, incomingSize) for every CRC32 and Name entry so multiple
 * BotW mods (skins, actors, dubbing/subtitles, Navi, etc.) can coexist without RSTB crashes.
 *
 * Also merges Tears of the Kingdom RESTBL tables (ResourceSizeTable.Product.<ver>.rsizetable.zs,
 * plain zstd) the same way: union of both tables, larger size wins, hash/name tables kept sorted.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ModInstaller::rstb {

/** @brief Returns true if targetPath points to a BotW RSTB or TotK RESTBL resource size table */
bool isRstbPath(const std::string& targetPath);

/**
 * @brief Merge two RSTB payloads (raw or Yaz0-compressed) into outMerged.
 * @return true on verified lossless merge; false if either payload is invalid/unsupported
 */
bool mergeBytes(const std::vector<uint8_t>& existingData,
                const std::vector<uint8_t>& incomingData,
                std::vector<uint8_t>& outMerged);

} // namespace ModInstaller::rstb
