/**
 * cheatSanitizer - Atmosphere dmnt:cht cheat text validator, sanitizer, and merger (GPL-2.0)
 *
 * Enforces Atmosphere's exact CheatProcessManager::ParseCheats() constraints so that
 * generated or installed /atmosphere/contents/<TID>/cheats/<BID>.txt files are never
 * silently rejected by dmnt:cht / EdiZon:
 *   - Max 127 regular [...] cheats + at most 1 {Master} cheat (MaxCheatCount = 0x80)
 *   - Max 256 32-bit hex opcodes per cheat (CheatDefinition::opcodes[0x100])
 *   - Title clamped to <= 63 UTF-8 bytes (avoids Atmosphere's 0x40 off-by-one null write)
 *   - Strictly 8-hex-digit opcode tokens only (strips UTF-8 BOM, stray comments, bad lines)
 *   - Total output strictly < 64 KB (g_text_file_buffer[64_KB])
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace cheatSanitizer {

constexpr size_t MAX_REGULAR_CHEATS = 127;
constexpr size_t MAX_OPCODES_PER_CHEAT = 256;
constexpr size_t MAX_TITLE_BYTES = 63;
constexpr size_t MAX_FILE_BYTES = 64000;

struct CheatBlock {
    std::string title;                // Cleaned title without outer [] / {} (<= 63 UTF-8 bytes)
    bool isMaster = false;            // true for {...}, false for [...]
    std::vector<std::string> lines;   // Validated opcode lines (8-char hex tokens separated by single space)
    size_t opcodeCount = 0;           // Total 32-bit opcodes (1..256)
};

struct SanitizeResult {
    std::string txtContent;           // 100% Atmosphere dmnt:cht compliant .txt content
    std::vector<std::string> titles;  // Kept cheat titles (formatted as [Name] or {Master})
    size_t regularCount = 0;
    bool hasMaster = false;
    size_t droppedInvalid = 0;        // Skipped due to 0 opcodes, >256 opcodes, malformed opcodes, or extra master
    size_t droppedLimit = 0;          // Trimmed due to Atmosphere 127-cheat or 64 KB buffer limit
    bool modified = false;            // True if sanitized output differs from raw input
};

/** @brief True if path points to /atmosphere/contents/<TID>/cheats/<16-hex>.txt (case-insensitive) */
bool isAtmosphereCheatTxtPath(const std::string& path);

/** @brief Parse raw cheat text into Atmosphere-valid CheatBlocks (zero exceptions) */
std::vector<CheatBlock> parseBlocks(const std::string& rawText, size_t* outDroppedInvalid = nullptr);

/** @brief Serialize blocks into 100% Atmosphere dmnt:cht compliant .txt */
SanitizeResult serializeBlocks(const std::vector<CheatBlock>& blocks);

/** @brief Parse and sanitize raw Atmosphere cheat .txt text */
SanitizeResult sanitizeText(const std::string& rawText);

/** @brief Merge existing cheat .txt and incoming cheat .txt (deduplicated, Atmosphere-compliant) */
SanitizeResult mergeTexts(const std::string& existingText, const std::string& incomingText);

/**
 * @brief Validate Atmosphere / EdiZon toggles.txt syntax (matches dmnt_cheat_api ParseCheatToggles).
 * Returns false for 0-byte, >= 64KB, or malformed toggles files that would make dmnt:cht abort loading.
 */
bool isValidTogglesFile(const std::string& rawText);

/**
 * @brief Given an installed cheat file path (.../cheats/<BID>.txt), delete sibling toggles.txt
 * ONLY if it exists and is empty (0 bytes) or corrupted/unparseable by Atmosphere dmnt:cht.
 * Preserves valid non-empty toggles.txt files untouched. Returns true if a broken file was removed.
 */
bool cleanupBrokenTogglesForCheatPath(const std::string& cheatTxtPath);

/**
 * @brief Scan /atmosphere/contents/<TID>/cheats/toggles.txt and remove indisputably broken
 * (0-byte or >= 64 KB) toggles.txt files left behind by older tools or uninstalled cheat packs.
 * Never touches valid non-empty toggles.txt files. Returns the number of cleaned files.
 */
size_t cleanupEmptyTogglesOnSd();

} // namespace cheatSanitizer
