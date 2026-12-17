/**
 * PchtxtConverter - pchtxt 文本补丁转 IPS32 二进制
 */

#include "utils/pchtxtConverter.hpp"
#include <borealis/core/i18n.hpp>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace {

constexpr size_t NSOBID_MAX_LEN = 64;
constexpr size_t OFFSET_HEX_LEN = 8;
constexpr size_t PATCH_LINE_MIN_LEN = 11;

struct Patch {
    uint32_t offset;          // 补丁写入偏移
    std::vector<uint8_t> data; // 补丁二进制数据
};

// ============================================================================
// 基础工具方法
// ============================================================================

bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

uint8_t hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return 10 + (c - 'A');
}

const char* skipSpaces(const char* p) {
    while (*p == ' ' || *p == '\t') ++p;
    return p;
}

size_t tokenLen(const char* p) {
    size_t len = 0;
    while (p[len] && p[len] != ' ' && p[len] != '\t' &&
        p[len] != '/' && p[len] != '\r' && p[len] != '\n')
        ++len;
    return len;
}

// ============================================================================
// 大端写入
// ============================================================================

void writeBE32(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
}

void writeBE16(std::vector<uint8_t>& buf, uint16_t val) {
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
}

// ============================================================================
// 解析方法
// ============================================================================

std::string parseNsobid(const char* line) {
    if (strlen(line) <= 8 || line[0] != '@') return {};

    char prefix[8];
    memcpy(prefix, line + 1, 7);
    prefix[7] = '\0';
    for (int i = 0; i < 7; ++i)
        if (prefix[i] >= 'A' && prefix[i] <= 'Z')
            prefix[i] += 32;

    if (strcmp(prefix, "nsobid-") != 0) return {};

    const char* idStart = line + 8;
    size_t idLen = 0;
    while (idLen < NSOBID_MAX_LEN && isHexChar(idStart[idLen]))
        ++idLen;

    if (idLen == 0) return {};
    return std::string(idStart, idLen);
}

bool startsWithIgnoreCase(const char* s, const char* prefix) {
    while (*prefix) {
        char a = *s;
        char b = *prefix;
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
        if (a != b) return false;
        ++s;
        ++prefix;
    }
    return true;
}

bool handleDirective(const char* cmd, bool& enabled, int32_t& offsetShift, bool& sawToggle) {
    // Endianness markers are metadata only; they must never toggle the enabled state
    if (startsWithIgnoreCase(cmd, "little") || startsWithIgnoreCase(cmd, "big")) {
        return false;
    }
    if (cmd[0] == 'e' || cmd[0] == 'E') {
        enabled = true;
        sawToggle = true;
        return false;
    }
    if (cmd[0] == 's' || cmd[0] == 'S') {
        return true;
    }
    if (cmd[0] == 'd' || cmd[0] == 'D') {
        enabled = false;
        sawToggle = true;
        return false;
    }
    if (cmd[0] == 'f' || cmd[0] == 'F') {
        if (strlen(cmd) < 4) return false;
        const char* flagBody = skipSpaces(cmd + 4);
        if (strncmp(flagBody, "offset_shift", 12) == 0) {
            const char* valStr = skipSpaces(flagBody + 12);
            offsetShift = static_cast<int32_t>(strtol(valStr, nullptr, 0));
        }
        return false;
    }
    enabled = false;
    return false;
}

std::string parseHexData(const char* p, size_t len, std::vector<uint8_t>& out) {
    if (len == 0) return brls::getStr("other/pchtxt/missingData");
    if (len % 2 != 0) return brls::getStr("other/pchtxt/oddLength");
    out.reserve(len / 2);
    for (size_t i = 0; i < len; i += 2) {
        if (!isHexChar(p[i]) || !isHexChar(p[i + 1])) return brls::getStr("other/pchtxt/invalidHex");
        out.push_back((hexVal(p[i]) << 4) | hexVal(p[i + 1]));
    }
    return {};
}

std::string parseStringData(const char* p, std::vector<uint8_t>& out) {
    while (*p && *p != '"') {
        if (*p == '\\') {
            ++p;
            switch (*p) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                case '0': out.push_back('\0'); break;
                default: return brls::getStr("other/pchtxt/unknownEscape");
            }
        } else {
            out.push_back(static_cast<uint8_t>(*p));
        }
        ++p;
    }
    if (*p != '"') return brls::getStr("other/pchtxt/unclosedString");
    out.push_back('\0');
    return {};
}

std::string parsePatchLine(const char* line, int32_t offsetShift, Patch& patch) {
    for (size_t i = 0; i < OFFSET_HEX_LEN; ++i)
        if (!isHexChar(line[i])) return brls::getStr("other/pchtxt/invalidOffset");

    char offsetBuf[9];
    memcpy(offsetBuf, line, 8);
    offsetBuf[8] = '\0';
    patch.offset = static_cast<uint32_t>(strtoul(offsetBuf, nullptr, 16));
    patch.offset += static_cast<uint32_t>(offsetShift);

    const char* dataStart = skipSpaces(line + OFFSET_HEX_LEN);
    if (*dataStart == '\0') return brls::getStr("other/pchtxt/missingData");

    if (*dataStart == '"')
        return parseStringData(dataStart + 1, patch.data);

    return parseHexData(dataStart, tokenLen(dataStart), patch.data);
}

// ============================================================================
// IPS32 生成
// ============================================================================

constexpr size_t IPS32_MAX_RECORD = 0xFFFF;
constexpr uint32_t IPS32_EOF_MARKER = 0x45454F46; // "EEOF" — an offset equal to this would be read as the footer

std::vector<uint8_t> generateIPS32(const std::vector<Patch>& patches, int& recordCount) {
    size_t totalSize = 5 + 4;
    for (auto& p : patches)
        totalSize += (4 + 2) * (p.data.size() / IPS32_MAX_RECORD + 1) + p.data.size();

    std::vector<uint8_t> buf;
    buf.reserve(totalSize);

    const char* header = "IPS32";
    buf.insert(buf.end(), header, header + 5);

    recordCount = 0;
    for (auto& p : patches) {
        // Split oversized patches into several records instead of silently dropping them
        size_t done = 0;
        while (done < p.data.size()) {
            size_t chunk = std::min(IPS32_MAX_RECORD, p.data.size() - done);
            uint32_t offset = p.offset + static_cast<uint32_t>(done);
            if (offset == IPS32_EOF_MARKER) {
                // Shift the record one byte back so its offset cannot collide with the footer marker
                if (offset == 0 || done == 0) break;
                offset -= 1;
                --done;
                chunk = std::min(IPS32_MAX_RECORD, p.data.size() - done);
            }
            writeBE32(buf, offset);
            writeBE16(buf, static_cast<uint16_t>(chunk));
            buf.insert(buf.end(), p.data.begin() + static_cast<ptrdiff_t>(done), p.data.begin() + static_cast<ptrdiff_t>(done + chunk));
            done += chunk;
            ++recordCount;
        }
    }

    const char* footer = "EEOF";
    buf.insert(buf.end(), footer, footer + 4);

    return buf;
}

bool isIps32Blob(const std::vector<uint8_t>& blob) {
    return blob.size() >= 9 &&
           std::memcmp(blob.data(), "IPS32", 5) == 0 &&
           std::memcmp(blob.data() + blob.size() - 4, "EEOF", 4) == 0;
}

std::string toUpperHex(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 32);
    }
    return s;
}

} // namespace

// ============================================================================
// 公开接口
// ============================================================================

PchtxtConverter::Result PchtxtConverter::convert(const void* data, size_t size) {
    Result result{};

    if (!data || size == 0) {
        result.errorMsg = brls::getStr("other/pchtxt/emptyData");
        return result;
    }

    const char* rawData = static_cast<const char*>(data);
    size_t rawSize = size;
    // Strip UTF-8 BOM if present
    if (rawSize >= 3 &&
        static_cast<unsigned char>(rawData[0]) == 0xEF &&
        static_cast<unsigned char>(rawData[1]) == 0xBB &&
        static_cast<unsigned char>(rawData[2]) == 0xBF) {
        rawData += 3;
        rawSize -= 3;
    }

    std::istringstream stream(std::string(rawData, rawSize));
    std::string line;
    int lineNum = 0;

    auto readLine = [&]() -> bool {
        if (!std::getline(stream, line)) return false;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t firstNonWs = 0;
        while (firstNonWs < line.size() && (line[firstNonWs] == ' ' || line[firstNonWs] == '\t')) {
            ++firstNonWs;
        }
        if (firstNonWs > 0) line.erase(0, firstNonWs);
        return true;
    };

    // A pchtxt file may contain one or more "@nsobid-<BUILD_ID>" sections. Each section is
    // converted to its own IPS32 module. Lines before the first @nsobid (title, comments,
    // @little-endian/@big-endian metadata) are ignored.
    struct Section {
        std::string nsobid;
        bool sawToggle = false;          // saw @enabled / @disabled in this section
        std::vector<Patch> enabledPatches;
        std::vector<Patch> implicitPatches; // patch lines seen while no toggle directive existed yet
    };
    std::vector<Section> sections;
    std::string firstError;

    bool enabled = false;
    int32_t offsetShift = 0;
    bool stopped = false;

    while (!stopped && readLine()) {
        ++lineNum;

        if (line.empty() || line[0] == '#' || line[0] == '/')
            continue;

        if (line[0] == '@') {
            std::string id = parseNsobid(line.c_str());
            if (!id.empty()) {
                sections.push_back({});
                sections.back().nsobid = toUpperHex(std::move(id));
                enabled = false;
                // offset_shift is global IPSwitch state: it persists across sections and may be set before @nsobid
                continue;
            }
            if (sections.empty()) {
                // Before the first @nsobid only flags matter (e.g. "@flag offset_shift 0x100"); never toggles
                if (line.size() > 1 && (line[1] == 'f' || line[1] == 'F')) {
                    bool ignoredEnabled = false;
                    bool ignoredToggle = false;
                    handleDirective(line.c_str() + 1, ignoredEnabled, offsetShift, ignoredToggle);
                }
                continue;
            }
            bool sawToggle = sections.back().sawToggle;
            if (handleDirective(line.c_str() + 1, enabled, offsetShift, sawToggle)) stopped = true;
            sections.back().sawToggle = sawToggle;
            continue;
        }

        if (sections.empty() || line.size() < PATCH_LINE_MIN_LEN)
            continue;

        Section& sec = sections.back();
        if (sec.sawToggle && !enabled) continue;

        Patch patch;
        std::string err = parsePatchLine(line.c_str(), offsetShift, patch);
        if (!err.empty()) {
            // Tolerate a single malformed line (typo, stray text) instead of rejecting the whole mod
            ++result.skippedLines;
            if (firstError.empty()) firstError = brls::getStr("other/pchtxt/lineError", std::to_string(lineNum), err);
            continue;
        }

        if (sec.sawToggle) sec.enabledPatches.push_back(std::move(patch));
        else sec.implicitPatches.push_back(std::move(patch));
    }

    if (sections.empty()) {
        result.errorMsg = brls::getStr("other/pchtxt/missingNsobid");
        return result;
    }

    for (auto& sec : sections) {
        // Files that never use @enabled/@disabled are treated as "always enabled"
        std::vector<Patch>& patches = sec.sawToggle ? sec.enabledPatches : sec.implicitPatches;
        if (patches.empty()) continue;

        // Merge sections that repeat the same build id
        Module* target = nullptr;
        for (auto& m : result.modules) {
            if (m.nsobid == sec.nsobid) target = &m;
        }
        int records = 0;
        std::vector<uint8_t> ips = generateIPS32(patches, records);
        if (target) {
            std::vector<uint8_t> merged;
            if (mergeIps32(target->ipsData, ips, merged)) {
                target->ipsData = std::move(merged);
                target->patchCount += records;
            }
        } else {
            Module mod;
            mod.nsobid = sec.nsobid;
            mod.ipsData = std::move(ips);
            mod.patchCount = records;
            result.modules.push_back(std::move(mod));
        }
    }

    if (result.modules.empty()) {
        result.errorMsg = firstError.empty() ? brls::getStr("other/pchtxt/noPatchFound") : firstError;
        return result;
    }

    result.nsobid = result.modules.front().nsobid;
    result.ipsData = result.modules.front().ipsData;
    result.success = true;
    return result;
}

bool PchtxtConverter::mergeIps32(const std::vector<uint8_t>& base, const std::vector<uint8_t>& extra, std::vector<uint8_t>& out) {
    if (!isIps32Blob(base) || !isIps32Blob(extra)) return false;
    out.clear();
    out.reserve(base.size() + extra.size() - 9);
    out.insert(out.end(), base.begin(), base.end() - 4);           // header + base records
    out.insert(out.end(), extra.begin() + 5, extra.end());          // extra records + footer
    return true;
}
