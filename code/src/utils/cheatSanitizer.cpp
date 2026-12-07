/**
 * cheatSanitizer - Atmosphere dmnt:cht cheat text validator, sanitizer, and merger (GPL-2.0)
 */

#include "utils/cheatSanitizer.hpp"
#include "utils/appLog.hpp"
#include "utils/fsHelper.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unordered_set>

namespace cheatSanitizer {

namespace {

bool isAsciiSpace(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return uc == ' ' || uc == '\t' || uc == '\n' || uc == '\r' || uc == '\v' || uc == '\f';
}

bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

char asciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string toLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = asciiLower(c);
    return out;
}

std::string trimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && isAsciiSpace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && isAsciiSpace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

/** @brief Normalize UTF-8 non-breaking spaces (U+00A0) to ASCII space and strip BOM/ZWSP */
std::string normalizeUnicodeSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        // UTF-8 NBSP: C2 A0 -> ASCII space
        if (c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xA0) {
            out.push_back(' ');
            i += 2;
            continue;
        }
        // UTF-8 BOM (EF BB BF) or ZWSP (E2 80 8B) -> strip
        if (c == 0xEF && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i + 1]) == 0xBB &&
            static_cast<unsigned char>(s[i + 2]) == 0xBF) {
            i += 3;
            continue;
        }
        if (c == 0xE2 && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x8B) {
            i += 3;
            continue;
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

/** @brief Truncate a UTF-8 string cleanly to at most maxBytes without splitting a multibyte codepoint */
std::string clampUtf8Bytes(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    // Back up past UTF-8 continuation bytes (10xxxxxx)
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut);
}

/** @brief Clean a cheat header title so it never breaks Atmosphere's parser or 63-byte readable_name cap */
std::string cleanTitle(const std::string& raw, bool isMaster) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    for (unsigned char c : raw) {
        // Strip control characters and nested closing delimiters that would terminate Atmosphere's header scan early
        if (c < 0x20 || c == 0x7F) continue;
        if (!isMaster && (c == '[' || c == ']')) continue;
        if (isMaster && (c == '{' || c == '}')) continue;
        cleaned.push_back(static_cast<char>(c));
    }
    cleaned = trimAscii(cleaned);
    if (cleaned.empty()) cleaned = isMaster ? "Master Code" : "Cheat";
    cleaned = clampUtf8Bytes(cleaned, MAX_TITLE_BYTES);
    cleaned = trimAscii(cleaned);
    if (cleaned.empty()) cleaned = isMaster ? "Master Code" : "Cheat";
    return cleaned;
}

bool isMostlyAsciiTitle(const std::string& title) {
    for (unsigned char c : title) {
        if (c >= 0x80) return false;
    }
    return true;
}

enum class LineParseStatus {
    IgnoreComment,   // Empty or non-opcode prose/comment line (safe to skip)
    ValidOpcodes,    // 1..N valid 8-hex-digit opcodes parsed
    MalformedOpcode, // Looks like broken/corrupted hex instruction (reject enclosing cheat block)
};

/**
 * @brief Parse a single body line inside a cheat block.
 *
 * Accepts 1+ space/tab-separated 8-hex-digit words (optional trailing // or # comment).
 * Ignores pure prose/comment lines (zero hex tokens) so stray author notes never break a file.
 * Flags mixed/truncated hex lines (e.g. "04000000 B4 0B090") as MalformedOpcode so corrupted
 * instructions are not written to Switch game memory.
 */
LineParseStatus parseOpcodeLine(const std::string& line, std::string& outCleanLine, size_t& outCount) {
    outCleanLine.clear();
    outCount = 0;

    // Strip inline // or # comments
    std::string work = line;
    size_t commentPos = work.find("//");
    size_t hashPos = work.find('#');
    if (hashPos != std::string::npos && (commentPos == std::string::npos || hashPos < commentPos)) {
        commentPos = hashPos;
    }
    if (commentPos != std::string::npos) {
        work = work.substr(0, commentPos);
    }
    work = trimAscii(work);
    if (work.empty()) return LineParseStatus::IgnoreComment;

    // Split by ASCII whitespace
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < work.size()) {
        while (pos < work.size() && isAsciiSpace(work[pos])) ++pos;
        if (pos >= work.size()) break;
        size_t start = pos;
        while (pos < work.size() && !isAsciiSpace(work[pos])) ++pos;
        tokens.push_back(work.substr(start, pos - start));
    }
    if (tokens.empty()) return LineParseStatus::IgnoreComment;

    size_t validHex8 = 0;
    size_t partialHex = 0;
    size_t nonHexWord = 0;

    for (const auto& tok : tokens) {
        bool allHex = !tok.empty();
        for (char c : tok) {
            if (!isHexChar(c)) {
                allHex = false;
                break;
            }
        }
        if (allHex && tok.size() == 8) {
            ++validHex8;
        } else if (allHex) {
            ++partialHex;
        } else {
            ++nonHexWord;
        }
    }

    if (validHex8 == tokens.size()) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (i > 0) outCleanLine.push_back(' ');
            outCleanLine += tokens[i];
        }
        outCount = validHex8;
        return LineParseStatus::ValidOpcodes;
    }

    // If the line had valid 8-hex opcodes mixed with broken hex (like "04000000 B4 0B090"), reject the block
    if (validHex8 > 0 || (partialHex > 0 && nonHexWord == 0)) {
        return LineParseStatus::MalformedOpcode;
    }

    // Pure prose / comment line (e.g. "Expand", "boss no move", "Note: ...") -> skip cleanly
    return LineParseStatus::IgnoreComment;
}

std::string formatBlockText(const CheatBlock& b) {
    std::string s;
    s.reserve(b.title.size() + 4 + b.lines.size() * 28);
    s.push_back(b.isMaster ? '{' : '[');
    s += b.title;
    s.push_back(b.isMaster ? '}' : ']');
    s.push_back('\n');
    for (const auto& l : b.lines) {
        s += l;
        s.push_back('\n');
    }
    s.push_back('\n');
    return s;
}

} // namespace

bool isAtmosphereCheatTxtPath(const std::string& path) {
    // Match ".../cheats/<16-hex>.txt" (case-insensitive)
    std::string low = toLowerAscii(path);
    size_t slash = low.rfind('/');
    if (slash == std::string::npos || slash < 7) return false;

    std::string fileName = low.substr(slash + 1);
    if (fileName.size() != 20 || fileName.compare(16, 4, ".txt") != 0) return false;
    for (size_t i = 0; i < 16; ++i) {
        if (!isHexChar(fileName[i])) return false;
    }

    // Immediate parent directory must be "cheats"
    size_t prevSlash = low.rfind('/', slash - 1);
    std::string parentDir = (prevSlash == std::string::npos)
        ? low.substr(0, slash)
        : low.substr(prevSlash + 1, slash - prevSlash - 1);
    return parentDir == "cheats";
}

std::vector<CheatBlock> parseBlocks(const std::string& rawText, size_t* outDroppedInvalid) {
    std::vector<CheatBlock> blocks;
    size_t dropped = 0;

    // Strip UTF-8 BOM if present
    size_t pos = 0;
    if (rawText.size() >= 3 &&
        static_cast<unsigned char>(rawText[0]) == 0xEF &&
        static_cast<unsigned char>(rawText[1]) == 0xBB &&
        static_cast<unsigned char>(rawText[2]) == 0xBF) {
        pos = 3;
    }

    bool inBlock = false;
    bool blockCorrupted = false;
    CheatBlock cur;

    auto flushCurrent = [&]() {
        if (!inBlock) return;
        if (!blockCorrupted && cur.opcodeCount > 0 && cur.opcodeCount <= MAX_OPCODES_PER_CHEAT) {
            blocks.push_back(std::move(cur));
        } else {
            ++dropped;
        }
        cur = CheatBlock{};
        inBlock = false;
        blockCorrupted = false;
    };

    while (pos < rawText.size()) {
        size_t nl = rawText.find('\n', pos);
        std::string line = (nl == std::string::npos) ? rawText.substr(pos) : rawText.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? rawText.size() : nl + 1;

        std::string trimmed = trimAscii(normalizeUnicodeSpaces(line));
        if (trimmed.empty()) continue;

        if (trimmed.front() == '[' || trimmed.front() == '{') {
            bool isMaster = (trimmed.front() == '{');
            char closeCh = isMaster ? '}' : ']';
            size_t closePos = trimmed.rfind(closeCh);
            if (closePos != std::string::npos && closePos > 0) {
                flushCurrent();
                cur = CheatBlock{};
                cur.isMaster = isMaster;
                cur.title = cleanTitle(trimmed.substr(1, closePos - 1), isMaster);
                inBlock = true;
                blockCorrupted = false;

                // Handle rare single-line format: "[Title] 04000000 00123456 00000001"
                if (closePos + 1 < trimmed.size()) {
                    std::string rest = trimAscii(trimmed.substr(closePos + 1));
                    if (!rest.empty()) {
                        std::string cleanOp;
                        size_t opCnt = 0;
                        auto st = parseOpcodeLine(rest, cleanOp, opCnt);
                        if (st == LineParseStatus::ValidOpcodes) {
                            cur.lines.push_back(std::move(cleanOp));
                            cur.opcodeCount += opCnt;
                        }
                    }
                }
                continue;
            }
        }

        if (!inBlock || blockCorrupted) continue;

        std::string cleanOp;
        size_t opCnt = 0;
        auto st = parseOpcodeLine(trimmed, cleanOp, opCnt);
        if (st == LineParseStatus::ValidOpcodes) {
            if (cur.opcodeCount + opCnt > MAX_OPCODES_PER_CHEAT) {
                blockCorrupted = true;
            } else {
                cur.lines.push_back(std::move(cleanOp));
                cur.opcodeCount += opCnt;
            }
        } else if (st == LineParseStatus::MalformedOpcode) {
            blockCorrupted = true;
        }
    }

    flushCurrent();
    if (outDroppedInvalid) *outDroppedInvalid = dropped;
    return blocks;
}

SanitizeResult serializeBlocks(const std::vector<CheatBlock>& blocks) {
    SanitizeResult res;

    // 1. Separate master cheat (at most 1 allowed by Atmosphere) and deduplicated regular cheats
    bool hasMaster = false;
    CheatBlock masterBlock;
    std::vector<const CheatBlock*> regularBlocks;
    regularBlocks.reserve(blocks.size());

    std::unordered_set<std::string> seenTitles;
    for (const auto& b : blocks) {
        if (b.opcodeCount == 0 || b.opcodeCount > MAX_OPCODES_PER_CHEAT || b.lines.empty()) {
            res.droppedInvalid++;
            continue;
        }
        if (b.isMaster) {
            if (!hasMaster) {
                masterBlock = b;
                hasMaster = true;
            } else {
                res.droppedInvalid++;
            }
            continue;
        }
        std::string key = toLowerAscii(b.title);
        if (!seenTitles.insert(key).second) continue;
        regularBlocks.push_back(&b);
    }

    // 2. If more than 127 regular cheats exist (e.g. BotW with 217 cheats including 100+ CJK weapon spawners),
    //    keep ASCII/core gameplay cheats first while preserving relative order in both buckets.
    if (regularBlocks.size() > MAX_REGULAR_CHEATS) {
        std::vector<const CheatBlock*> asciiFirst;
        std::vector<const CheatBlock*> nonAscii;
        asciiFirst.reserve(regularBlocks.size());
        for (const auto* b : regularBlocks) {
            if (isMostlyAsciiTitle(b->title)) asciiFirst.push_back(b);
            else nonAscii.push_back(b);
        }
        asciiFirst.insert(asciiFirst.end(), nonAscii.begin(), nonAscii.end());
        regularBlocks = std::move(asciiFirst);
    }

    // 3. Emit master cheat first, then up to 127 regular cheats while staying strictly under 64 KB
    if (hasMaster) {
        std::string chunk = formatBlockText(masterBlock);
        if (chunk.size() <= MAX_FILE_BYTES) {
            res.txtContent += chunk;
            res.titles.push_back("{" + masterBlock.title + "}");
            res.hasMaster = true;
        } else {
            res.droppedLimit++;
        }
    }

    for (const auto* b : regularBlocks) {
        if (res.regularCount >= MAX_REGULAR_CHEATS) {
            res.droppedLimit++;
            continue;
        }
        std::string chunk = formatBlockText(*b);
        if (res.txtContent.size() + chunk.size() > MAX_FILE_BYTES) {
            res.droppedLimit++;
            continue;
        }
        res.txtContent += chunk;
        res.titles.push_back("[" + b->title + "]");
        res.regularCount++;
    }

    return res;
}

SanitizeResult sanitizeText(const std::string& rawText) {
    size_t parseDropped = 0;
    auto blocks = parseBlocks(rawText, &parseDropped);
    auto res = serializeBlocks(blocks);
    res.droppedInvalid += parseDropped;
    res.modified = (res.txtContent != rawText);
    return res;
}

SanitizeResult mergeTexts(const std::string& existingText, const std::string& incomingText) {
    size_t d1 = 0, d2 = 0;
    auto blocks = parseBlocks(existingText, &d1);
    auto incoming = parseBlocks(incomingText, &d2);
    blocks.insert(blocks.end(), std::make_move_iterator(incoming.begin()), std::make_move_iterator(incoming.end()));
    auto res = serializeBlocks(blocks);
    res.droppedInvalid += (d1 + d2);
    res.modified = (res.txtContent != existingText);
    return res;
}

bool isValidTogglesFile(const std::string& rawText) {
    // Reject empty (0-byte), >= 64KB, or binary/null-containing toggles.txt
    if (rawText.empty() || rawText.size() >= MAX_FILE_BYTES) return false;
    if (rawText.find('\0') != std::string::npos) return false;

    const size_t len = rawText.size();
    size_t i = 0;

    // Strip optional UTF-8 BOM
    if (len >= 3 &&
        static_cast<unsigned char>(rawText[0]) == 0xEF &&
        static_cast<unsigned char>(rawText[1]) == 0xBB &&
        static_cast<unsigned char>(rawText[2]) == 0xBF) {
        i = 3;
    }

    // Matches Atmosphere dmnt_cheat_api ParseCheatToggles:
    // accepts both single-line "[Cheat Name] 1" and EdiZon multi-line "[Cheat Name]\n1" / "[Cheat Name]\ntrue"
    size_t entryCount = 0;
    while (i < len) {
        if (isAsciiSpace(rawText[i])) {
            ++i;
            continue;
        }
        if (rawText[i] != '[') return false;

        // Find the last ']' before the end of the current line (handles nested brackets in titles safely)
        size_t lineEnd = rawText.find('\n', i + 1);
        if (lineEnd == std::string::npos) lineEnd = len;
        size_t closePos = std::string::npos;
        for (size_t k = lineEnd; k > i + 1; --k) {
            if (rawText[k - 1] == ']') {
                closePos = k - 1;
                break;
            }
        }
        if (closePos == std::string::npos) return false;
        if ((closePos - i - 1) > MAX_TITLE_BYTES) return false;

        // Advance past ']' and skip any ASCII whitespace including newlines
        i = closePos + 1;
        while (i < len && isAsciiSpace(rawText[i])) ++i;
        if (i >= len) return false;

        size_t tokStart = i;
        while (i < len && !isAsciiSpace(rawText[i])) ++i;
        size_t tokLen = i - tokStart;
        if (tokLen == 0 || tokLen >= 8) return false;

        std::string tok = toLowerAscii(rawText.substr(tokStart, tokLen));
        if (tok != "1" && tok != "0" && tok != "true" && tok != "false" && tok != "on" && tok != "off") {
            return false;
        }
        ++entryCount;
    }

    return entryCount > 0;
}

bool cleanupBrokenTogglesForCheatPath(const std::string& cheatTxtPath) {
    if (!isAtmosphereCheatTxtPath(cheatTxtPath)) return false;
    size_t slash = cheatTxtPath.rfind('/');
    if (slash == std::string::npos) return false;

    std::string togglesPath = cheatTxtPath.substr(0, slash + 1) + "toggles.txt";
    if (!fs::fileExists(togglesPath)) return false;

    int64_t sz = fs::getFileSize(togglesPath);
    if (sz <= 0 || sz >= static_cast<int64_t>(MAX_FILE_BYTES)) {
        return fs::deleteFile(togglesPath);
    }

    auto bytes = fs::readFile(togglesPath);
    std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!isValidTogglesFile(text)) {
        return fs::deleteFile(togglesPath);
    }
    return false;
}

size_t cleanupEmptyTogglesOnSd() {
    static const char* kContentsDir = "/atmosphere/contents";
    DIR* dir = opendir(kContentsDir);
    if (!dir) return 0;

    size_t cleaned = 0;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name || ent->d_name[0] == '.') continue;
        std::string tid(ent->d_name);
        if (tid.size() != 16) continue;

        std::string cheatsDir = std::string(kContentsDir) + "/" + tid + "/cheats";
        std::string togglesPath = cheatsDir + "/toggles.txt";
        struct stat st{};
        if (stat(togglesPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;

        if (st.st_size <= 0 || st.st_size >= static_cast<off_t>(MAX_FILE_BYTES)) {
            if (fs::deleteFile(togglesPath)) {
                appLog::info("Cheats", "Auto-removed broken toggles.txt (" +
                             std::to_string(static_cast<long long>(st.st_size)) + " B): " + togglesPath);
                fs::deleteEmptyDir(cheatsDir);
                ++cleaned;
            }
        }
    }
    closedir(dir);
    return cleaned;
}

} // namespace cheatSanitizer
