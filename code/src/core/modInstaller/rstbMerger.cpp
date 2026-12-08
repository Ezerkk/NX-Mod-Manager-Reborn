/**
 * rstbMerger - Clean-room BotW ResourceSizeTable (.srsizetable / .rsizetable) auto-merger (GPL-2.0)
 */

#include "core/modInstaller/rstbMerger.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_map>
#include <utility>

namespace ModInstaller::rstb {

namespace {

constexpr size_t MAX_RSTB_UNCOMPRESSED_BYTES = 8 * 1024 * 1024; // 8 MB RAM cap
constexpr size_t RSTB_NAME_FIELD_BYTES = 128;

uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void appendU32(std::vector<uint8_t>& out, uint32_t v, bool bigEndian) {
    if (bigEndian) {
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    } else {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    }
}

bool isYaz0(const std::vector<uint8_t>& data) {
    return data.size() >= 16 &&
           data[0] == 'Y' && data[1] == 'a' && data[2] == 'z' && data[3] == '0';
}

bool decompressYaz0(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst) {
    if (!isYaz0(src)) return false;

    // Yaz0 uncompressed size in header is always big-endian
    uint32_t uncompSize = readBE32(src.data() + 4);
    if (uncompSize == 0 || uncompSize > MAX_RSTB_UNCOMPRESSED_BYTES) return false;

    dst.assign(uncompSize, 0);
    size_t srcPos = 16;
    size_t dstPos = 0;

    while (dstPos < uncompSize) {
        if (srcPos >= src.size()) return false;
        uint8_t flags = src[srcPos++];

        for (int bit = 7; bit >= 0 && dstPos < uncompSize; --bit) {
            if ((flags & (1u << bit)) != 0) {
                if (srcPos >= src.size()) return false;
                dst[dstPos++] = src[srcPos++];
            } else {
                if (srcPos + 2 > src.size()) return false;
                uint8_t b1 = src[srcPos++];
                uint8_t b2 = src[srcPos++];
                size_t dist = ((static_cast<size_t>(b1 & 0x0F) << 8) | static_cast<size_t>(b2)) + 1;
                size_t len = static_cast<size_t>(b1 >> 4);
                if (len == 0) {
                    if (srcPos >= src.size()) return false;
                    len = static_cast<size_t>(src[srcPos++]) + 0x12;
                } else {
                    len += 2;
                }
                if (dist > dstPos || dstPos + len > uncompSize) return false;
                for (size_t k = 0; k < len; ++k) {
                    dst[dstPos] = dst[dstPos - dist];
                    ++dstPos;
                }
            }
        }
    }

    return dstPos == uncompSize;
}

/**
 * @brief Fast clean-room LZ77 Yaz0 compressor (4096-byte sliding window, 3-byte hash chain).
 *        Preserves the Yaz0 alignment header field and shrinks BotW ResourceSizeTable
 *        (~531 KB uncompressed) down to ~260-350 KB instead of inflating it with literal blocks.
 */
void compressYaz0Fast(const std::vector<uint8_t>& raw, uint32_t alignment, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(16 + raw.size() / 2 + 1024);

    // Yaz0 header: magic + big-endian uncompressed size + big-endian alignment + 4 reserved zero bytes
    out.push_back('Y');
    out.push_back('a');
    out.push_back('z');
    out.push_back('0');
    appendU32(out, static_cast<uint32_t>(raw.size()), true);
    appendU32(out, alignment, true);
    appendU32(out, 0, true);

    const size_t n = raw.size();
    if (n == 0) return;

    constexpr size_t WINDOW_SIZE = 4096;
    constexpr size_t WINDOW_MASK = WINDOW_SIZE - 1;
    constexpr size_t HASH_SIZE = 32768;
    constexpr size_t HASH_MASK = HASH_SIZE - 1;
    constexpr int MAX_CHAIN = 24;
    constexpr size_t MAX_MATCH = 273; // 0xFF + 0x12

    std::vector<int32_t> head(HASH_SIZE, -1);
    std::vector<int32_t> prev(WINDOW_SIZE, -1);

    auto hash3 = [&](size_t pos) -> size_t {
        uint32_t v = (static_cast<uint32_t>(raw[pos]) << 16) |
                     (static_cast<uint32_t>(raw[pos + 1]) << 8) |
                     static_cast<uint32_t>(raw[pos + 2]);
        return ((v * 2654435761u) >> 17) & HASH_MASK;
    };

    auto insertPos = [&](size_t pos) {
        if (pos + 2 >= n) return;
        size_t h = hash3(pos);
        prev[pos & WINDOW_MASK] = head[h];
        head[h] = static_cast<int32_t>(pos);
    };

    size_t pos = 0;
    while (pos < n) {
        size_t flagPos = out.size();
        out.push_back(0);
        uint8_t flags = 0;

        for (int bit = 7; bit >= 0 && pos < n; --bit) {
            size_t bestLen = 0;
            size_t bestDist = 0;

            if (pos + 2 < n) {
                size_t h = hash3(pos);
                int32_t cand = head[h];
                size_t maxLen = std::min<size_t>(MAX_MATCH, n - pos);
                int steps = 0;

                while (cand >= 0 && steps < MAX_CHAIN) {
                    size_t cpos = static_cast<size_t>(cand);
                    if (pos <= cpos || (pos - cpos) > WINDOW_SIZE) break;

                    if (raw[cpos + bestLen] == raw[pos + bestLen] &&
                        raw[cpos] == raw[pos] &&
                        raw[cpos + 1] == raw[pos + 1] &&
                        raw[cpos + 2] == raw[pos + 2]) {
                        size_t len = 3;
                        while (len < maxLen && raw[cpos + len] == raw[pos + len]) {
                            ++len;
                        }
                        if (len > bestLen) {
                            bestLen = len;
                            bestDist = pos - cpos;
                            if (bestLen == maxLen) break;
                        }
                    }

                    int32_t nextCand = prev[cpos & WINDOW_MASK];
                    if (nextCand >= cand) break;
                    cand = nextCand;
                    ++steps;
                }
            }

            if (bestLen >= 3) {
                size_t disp = bestDist - 1;
                if (bestLen <= 17) {
                    out.push_back(static_cast<uint8_t>(((bestLen - 2) << 4) | ((disp >> 8) & 0x0F)));
                    out.push_back(static_cast<uint8_t>(disp & 0xFF));
                } else {
                    out.push_back(static_cast<uint8_t>((disp >> 8) & 0x0F));
                    out.push_back(static_cast<uint8_t>(disp & 0xFF));
                    out.push_back(static_cast<uint8_t>(bestLen - 0x12));
                }
                for (size_t k = 0; k < bestLen; ++k) {
                    insertPos(pos + k);
                }
                pos += bestLen;
            } else {
                flags |= static_cast<uint8_t>(1u << bit);
                out.push_back(raw[pos]);
                insertPos(pos);
                ++pos;
            }
        }

        out[flagPos] = flags;
    }
}

struct ParsedRstb {
    bool bigEndian = false;
    std::vector<std::pair<uint32_t, uint32_t>> crcEntries;
    std::vector<std::pair<std::string, uint32_t>> nameEntries;
};

bool parseRstb(const std::vector<uint8_t>& raw, ParsedRstb& out) {
    if (raw.size() < 12) return false;
    if (raw[0] != 'R' || raw[1] != 'S' || raw[2] != 'T' || raw[3] != 'B') return false;

    uint32_t crcLE = readLE32(raw.data() + 4);
    uint32_t nameLE = readLE32(raw.data() + 8);
    uint64_t sizeLE = 12ULL + static_cast<uint64_t>(crcLE) * 8ULL + static_cast<uint64_t>(nameLE) * (RSTB_NAME_FIELD_BYTES + 4ULL);

    uint32_t crcBE = readBE32(raw.data() + 4);
    uint32_t nameBE = readBE32(raw.data() + 8);
    uint64_t sizeBE = 12ULL + static_cast<uint64_t>(crcBE) * 8ULL + static_cast<uint64_t>(nameBE) * (RSTB_NAME_FIELD_BYTES + 4ULL);

    uint32_t crcCount = 0;
    uint32_t nameCount = 0;
    if (sizeLE == raw.size()) {
        out.bigEndian = false;
        crcCount = crcLE;
        nameCount = nameLE;
    } else if (sizeBE == raw.size()) {
        out.bigEndian = true;
        crcCount = crcBE;
        nameCount = nameBE;
    } else {
        return false;
    }

    auto readU32 = [&](size_t offset) -> uint32_t {
        return out.bigEndian ? readBE32(raw.data() + offset) : readLE32(raw.data() + offset);
    };

    out.crcEntries.clear();
    out.crcEntries.reserve(crcCount);
    size_t pos = 12;
    for (uint32_t i = 0; i < crcCount; ++i) {
        uint32_t crc = readU32(pos);
        uint32_t sz = readU32(pos + 4);
        out.crcEntries.emplace_back(crc, sz);
        pos += 8;
    }

    out.nameEntries.clear();
    out.nameEntries.reserve(nameCount);
    for (uint32_t i = 0; i < nameCount; ++i) {
        const char* namePtr = reinterpret_cast<const char*>(raw.data() + pos);
        size_t len = 0;
        while (len < RSTB_NAME_FIELD_BYTES && namePtr[len] != '\0') ++len;
        uint32_t sz = readU32(pos + RSTB_NAME_FIELD_BYTES);
        out.nameEntries.emplace_back(std::string(namePtr, len), sz);
        pos += RSTB_NAME_FIELD_BYTES + 4;
    }

    return true;
}

bool endsWithIgnoreCase(const std::string& str, const char* suffix) {
    size_t sufLen = std::strlen(suffix);
    if (str.size() < sufLen) return false;
    size_t off = str.size() - sufLen;
    for (size_t i = 0; i < sufLen; ++i) {
        char a = static_cast<char>(std::tolower(static_cast<unsigned char>(str[off + i])));
        char b = static_cast<char>(std::tolower(static_cast<unsigned char>(suffix[i])));
        if (a != b) return false;
    }
    return true;
}

} // namespace

bool isRstbPath(const std::string& targetPath) {
    return endsWithIgnoreCase(targetPath, "/resourcesizetable.product.srsizetable") ||
           endsWithIgnoreCase(targetPath, "/resourcesizetable.product.rsizetable");
}

bool mergeBytes(const std::vector<uint8_t>& existingData,
                const std::vector<uint8_t>& incomingData,
                std::vector<uint8_t>& outMerged) {
    if (existingData.empty() || incomingData.empty()) return false;

    bool wantYaz0 = isYaz0(existingData) || isYaz0(incomingData);
    uint32_t yaz0Align = 0;
    if (isYaz0(existingData)) yaz0Align = readBE32(existingData.data() + 8);
    else if (isYaz0(incomingData)) yaz0Align = readBE32(incomingData.data() + 8);

    std::vector<uint8_t> rawA;
    std::vector<uint8_t> rawB;
    const std::vector<uint8_t>* ptrA = &existingData;
    const std::vector<uint8_t>* ptrB = &incomingData;

    if (isYaz0(existingData)) {
        if (!decompressYaz0(existingData, rawA)) return false;
        ptrA = &rawA;
    }
    if (isYaz0(incomingData)) {
        if (!decompressYaz0(incomingData, rawB)) return false;
        ptrB = &rawB;
    }

    ParsedRstb a;
    ParsedRstb b;
    if (!parseRstb(*ptrA, a) || !parseRstb(*ptrB, b)) return false;
    if (a.bigEndian != b.bigEndian) return false;

    std::unordered_map<uint32_t, uint32_t> crcMap;
    crcMap.reserve(a.crcEntries.size() + b.crcEntries.size() / 4 + 16);
    for (const auto& [crc, sz] : a.crcEntries) {
        auto it = crcMap.find(crc);
        if (it == crcMap.end()) crcMap.emplace(crc, sz);
        else if (sz > it->second) it->second = sz;
    }
    for (const auto& [crc, sz] : b.crcEntries) {
        auto it = crcMap.find(crc);
        if (it == crcMap.end()) crcMap.emplace(crc, sz);
        else if (sz > it->second) it->second = sz;
    }

    std::vector<std::pair<uint32_t, uint32_t>> mergedCrc;
    mergedCrc.reserve(crcMap.size());
    for (const auto& kv : crcMap) mergedCrc.push_back(kv);
    std::sort(mergedCrc.begin(), mergedCrc.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.first < rhs.first;
    });

    std::unordered_map<std::string, uint32_t> nameMap;
    nameMap.reserve(a.nameEntries.size() + b.nameEntries.size() + 8);
    for (const auto& [name, sz] : a.nameEntries) {
        auto it = nameMap.find(name);
        if (it == nameMap.end()) nameMap.emplace(name, sz);
        else if (sz > it->second) it->second = sz;
    }
    for (const auto& [name, sz] : b.nameEntries) {
        auto it = nameMap.find(name);
        if (it == nameMap.end()) nameMap.emplace(name, sz);
        else if (sz > it->second) it->second = sz;
    }

    std::vector<std::pair<std::string, uint32_t>> mergedNames;
    mergedNames.reserve(nameMap.size());
    for (const auto& kv : nameMap) mergedNames.push_back(kv);
    std::sort(mergedNames.begin(), mergedNames.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.first < rhs.first;
    });

    // Serialize merged RSTB payload
    std::vector<uint8_t> mergedRaw;
    size_t rawTotal = 12 + mergedCrc.size() * 8 + mergedNames.size() * (RSTB_NAME_FIELD_BYTES + 4);
    if (rawTotal > MAX_RSTB_UNCOMPRESSED_BYTES) return false;
    mergedRaw.reserve(rawTotal);

    mergedRaw.push_back('R');
    mergedRaw.push_back('S');
    mergedRaw.push_back('T');
    mergedRaw.push_back('B');
    appendU32(mergedRaw, static_cast<uint32_t>(mergedCrc.size()), a.bigEndian);
    appendU32(mergedRaw, static_cast<uint32_t>(mergedNames.size()), a.bigEndian);

    for (const auto& [crc, sz] : mergedCrc) {
        appendU32(mergedRaw, crc, a.bigEndian);
        appendU32(mergedRaw, sz, a.bigEndian);
    }
    for (const auto& [name, sz] : mergedNames) {
        size_t copyLen = std::min<size_t>(name.size(), RSTB_NAME_FIELD_BYTES);
        mergedRaw.insert(mergedRaw.end(), name.begin(), name.begin() + static_cast<ptrdiff_t>(copyLen));
        for (size_t pad = copyLen; pad < RSTB_NAME_FIELD_BYTES; ++pad) mergedRaw.push_back(0);
        appendU32(mergedRaw, sz, a.bigEndian);
    }

    if (wantYaz0) {
        compressYaz0Fast(mergedRaw, yaz0Align, outMerged);
    } else {
        outMerged = std::move(mergedRaw);
    }
    return true;
}

} // namespace ModInstaller::rstb
