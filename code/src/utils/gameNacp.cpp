/**
 * gameNacp - 游戏 NACP 数据获取工具
 * 回退链：libnxtc 缓存 → libnx ns 服务
 */

#include "utils/gameNacp.hpp"
#include "utils/format.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <switch.h>
#include <zlib.h>

extern "C" {
#include <nxtc.h>
}

static constexpr size_t NACP_LANG_BLOCK_SIZE = 0x3000;
static constexpr size_t NACP_DECOMPRESS_BUF_SIZE = 0x6000;
static constexpr size_t NACP_COMPRESSION_OFFSET = 0x3215;
static constexpr uint8_t NACP_COMPRESSED_FLAG = 0x01;

/**
 * HOS 21.0.0+ 引入了压缩 NACP 标题块：nacp.lang[16] 区域不再直接存放
 * NacpLanguageEntry，而是 [u16 压缩长度 | zlib raw deflate 数据]。
 * nsGetApplicationControlData 返回的是未解压的原始数据，直接读 lang[i].name 会
 * 拿到二进制垃圾并导致越界崩溃。此函数检测压缩标志（偏移 0x3215），如果已压缩则
 * 用 zlib 解压后写回 lang 区域，使后续代码可以正常访问游戏名称。
 *
 * 解压算法参考：
 * - DarkMatterCore/libnxtc: nxtcDecompressNacpTitleBlock()
 * - masagrator/FPSLocker:   nacp_decompress()
 *
 * @param controlData 待检查并解压的 NACP 控制数据
 */
static void decompressNacpLang(NsApplicationControlData* controlData) {
    auto* raw = reinterpret_cast<uint8_t*>(&controlData->nacp);
    if (raw[NACP_COMPRESSION_OFFSET] != NACP_COMPRESSED_FLAG) return;

    uint16_t compressedSize = 0;
    std::memcpy(&compressedSize, raw, sizeof(uint16_t));
    if (compressedSize == 0 || compressedSize > NACP_LANG_BLOCK_SIZE - sizeof(uint16_t)) return;
    const uint8_t* compressedData = raw + sizeof(uint16_t);

    auto buf = std::make_unique<uint8_t[]>(NACP_DECOMPRESS_BUF_SIZE);
    z_stream strm{};
    if (inflateInit2(&strm, -15) != Z_OK) return;
    strm.next_in = const_cast<Bytef*>(compressedData);
    strm.avail_in = compressedSize;
    strm.next_out = buf.get();
    strm.avail_out = NACP_DECOMPRESS_BUF_SIZE;
    int ret = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (ret == Z_STREAM_END) {
        std::memcpy(raw, buf.get(), NACP_LANG_BLOCK_SIZE);
    }
}

/**
 * @brief 获取游戏当前安装内容的版本号
 * @param appId 游戏 appId
 * @return 当前安装内容版本号，查询失败时返回 0xFFFFFFFE
 */
static uint32_t getGameVersion(uint64_t appId) {
    NsApplicationContentMetaStatus entries[32]{};
    s32 count = 0;

    Result rc = nsListApplicationContentMetaStatus(appId, 0, entries, 32, &count);
    if (R_FAILED(rc) || count <= 0) return 0xFFFFFFFE;

    bool foundPatch = false;
    uint32_t bestPatchVer = 0;
    bool foundApp = false;
    uint32_t appVer = 0;

    s32 safeCount = count < 32 ? count : 32;
    for (s32 i = 0; i < safeCount; ++i) {
        if (entries[i].meta_type == NcmContentMetaType_Patch) {
            if (!foundPatch || entries[i].version > bestPatchVer) {
                bestPatchVer = entries[i].version;
                foundPatch = true;
            }
        } else if (entries[i].meta_type == NcmContentMetaType_Application) {
            if (!foundApp) {
                appVer = entries[i].version;
                foundApp = true;
            }
        }
    }

    if (foundPatch) return bestPatchVer;
    if (foundApp) return appVer;
    return entries[0].version;
}

namespace gameNacp {

static std::mutex g_nacpMutex;
static bool g_nacpInitialized = false;

void init() {
    std::lock_guard lock(g_nacpMutex);
    if (g_nacpInitialized) return;
    nsInitialize();
    nxtcInitialize();
    g_nacpInitialized = true;
}

void cleanup() {
    std::lock_guard lock(g_nacpMutex);
    if (!g_nacpInitialized) return;
    nxtcFlushCacheFile();
    nxtcExit();
    nsExit();
    g_nacpInitialized = false;
}

GameMetadata getGameNACP(uint64_t appId) {
    std::lock_guard lock(g_nacpMutex);
    GameMetadata meta;
    if (!g_nacpInitialized) return meta;

    uint32_t liveVersion = getGameVersion(appId);

    // 查缓存 + 比对版本
    NxTitleCacheApplicationMetadata* cached = nxtcGetApplicationMetadataEntryById(appId);
    if (cached && liveVersion == cached->version_info) {
        if (cached->name) meta.name = cached->name;
        if (cached->version) meta.version = cached->version;
        if (cached->icon_data && cached->icon_size > 0) {
            auto* data = static_cast<uint8_t*>(cached->icon_data);
            meta.icon.assign(data, data + cached->icon_size);
        }
        nxtcFreeApplicationMetadata(&cached);
        return meta;
    }
    if (cached) nxtcFreeApplicationMetadata(&cached);

    // 缓存未命中，调 ns 服务
    auto controlData = std::make_unique<NsApplicationControlData>();
    uint64_t jpegSize = 0;

    Result rc;
    if (hosversionAtLeast(20, 0, 0)) rc = nsGetApplicationControlData2(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), 0xFF, 0, &jpegSize, nullptr);
    else rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), &jpegSize);
    if (R_FAILED(rc)) return meta;

    decompressNacpLang(controlData.get());

    // 取游戏名（按系统语言）
    NacpLanguageEntry* langEntry = nullptr;
    rc = nacpGetLanguageEntry(&controlData->nacp, &langEntry);
    if (R_SUCCEEDED(rc) && langEntry && langEntry->name[0] != '\0') {
        meta.name = langEntry->name;
    }

    // 取版本号
    meta.version = controlData->nacp.display_version;

    // 取图标 JPEG 数据并写入 libnxtc 缓存
    if (jpegSize > sizeof(NacpStruct)) {
        size_t iconSize = jpegSize - sizeof(NacpStruct);
        meta.icon.assign(controlData->icon, controlData->icon + iconSize);
        nxtcAddEntry(appId, &controlData->nacp, iconSize, controlData->icon, true, liveVersion);
    }

    return meta;
}

std::string getEnglishName(uint64_t appId) {
    std::lock_guard lock(g_nacpMutex);
    if (!g_nacpInitialized) return "";
    auto controlData = std::make_unique<NsApplicationControlData>();
    uint64_t jpegSize = 0;

    Result rc;
    if (hosversionAtLeast(20, 0, 0)) rc = nsGetApplicationControlData2(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), 0xFF, 0, &jpegSize, nullptr);
    else rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), &jpegSize);

    std::string name;
    if (R_SUCCEEDED(rc)) {
        decompressNacpLang(controlData.get());
        const char* american = controlData->nacp.lang[0].name;  // AmericanEnglish
        const char* british = controlData->nacp.lang[1].name;   // BritishEnglish
        if (american[0] != '\0') name = american;
        else if (british[0] != '\0') name = british;
        else {
            // Fallback to first populated NACP language slot (handles JP/EU/indie titles)
            for (int i = 2; i < 16; ++i) {
                if (controlData->nacp.lang[i].name[0] != '\0') {
                    name = controlData->nacp.lang[i].name;
                    break;
                }
            }
        }
    }

    return name;
}

std::string getVersion(uint64_t appId) {
    std::lock_guard lock(g_nacpMutex);
    if (!g_nacpInitialized) return "";
    uint32_t liveVersion = getGameVersion(appId);
    NxTitleCacheApplicationMetadata* cached = nxtcGetApplicationMetadataEntryById(appId);
    if (cached && cached->version && liveVersion == cached->version_info) {
        std::string version = cached->version;
        nxtcFreeApplicationMetadata(&cached);
        return version;
    }
    if (cached) nxtcFreeApplicationMetadata(&cached);

    auto controlData = std::make_unique<NsApplicationControlData>();
    uint64_t jpegSize = 0;
    Result rc;
    if (hosversionAtLeast(20, 0, 0)) rc = nsGetApplicationControlData2(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), 0xFF, 0, &jpegSize, nullptr);
    else rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, appId, controlData.get(), sizeof(NsApplicationControlData), &jpegSize);
    std::string version;
    if (R_FAILED(rc)) return version;

    decompressNacpLang(controlData.get());
    version = controlData->nacp.display_version;

    if (jpegSize > sizeof(NacpStruct)) {
        size_t iconSize = jpegSize - sizeof(NacpStruct);
        nxtcAddEntry(appId, &controlData->nacp, iconSize, controlData->icon, true, liveVersion);
    }

    return version;
}

int64_t getInstalledUpdateVersion(uint64_t appId) {
    std::lock_guard lock(g_nacpMutex);
    if (!g_nacpInitialized || appId == 0) return -1;
    uint32_t ver = getGameVersion(appId);
    return (ver == 0xFFFFFFFE) ? -1 : static_cast<int64_t>(ver);
}

std::string getRunningBuildId(uint64_t appId) {
    if (appId == 0) return {};

    // Exact ABI layout of ams::dmnt::cheat::CheatProcessMetadata (0x70 bytes)
    struct DmntMemoryRegionExtents {
        uint64_t base;
        uint64_t size;
    };
    struct DmntCheatProcessMetadata {
        uint64_t process_id;
        uint64_t program_id;
        DmntMemoryRegionExtents main_nso_extents;
        DmntMemoryRegionExtents heap_extents;
        DmntMemoryRegionExtents alias_extents;
        DmntMemoryRegionExtents aslr_extents;
        uint8_t main_nso_module_id[0x20];
    };
    static_assert(sizeof(DmntCheatProcessMetadata) == 0x70, "DmntCheatProcessMetadata size mismatch");

    Service dmntSrv{};
    if (R_FAILED(smGetService(&dmntSrv, "dmnt:cht"))) return {};

    std::string buildId;
    uint8_t hasProcess = 0;
    Result rc = serviceDispatchOut(&dmntSrv, 65000, hasProcess); // HasCheatProcess

    // In Applet Mode a game may be suspended in background without cheats loaded yet;
    // ForceOpenCheatProcess lets us read its exact main NSO Build ID even for brand-new updates.
    if (R_SUCCEEDED(rc) && !hasProcess) {
        AppletType atype = appletGetAppletType();
        if (atype != AppletType_Application && atype != AppletType_SystemApplication) {
            if (R_SUCCEEDED(serviceDispatch(&dmntSrv, 65003))) { // ForceOpenCheatProcess
                hasProcess = 1;
            }
        }
    }

    if (hasProcess) {
        DmntCheatProcessMetadata meta{};
        if (R_SUCCEEDED(serviceDispatchOut(&dmntSrv, 65002, meta)) && meta.program_id == appId) {
            bool anyNonZero = false;
            for (int i = 0; i < 8; ++i) {
                if (meta.main_nso_module_id[i] != 0) {
                    anyNonZero = true;
                    break;
                }
            }
            if (anyNonZero) {
                char hex[17] = {0};
                std::snprintf(hex, sizeof(hex), "%02X%02X%02X%02X%02X%02X%02X%02X",
                    meta.main_nso_module_id[0], meta.main_nso_module_id[1],
                    meta.main_nso_module_id[2], meta.main_nso_module_id[3],
                    meta.main_nso_module_id[4], meta.main_nso_module_id[5],
                    meta.main_nso_module_id[6], meta.main_nso_module_id[7]);
                buildId = hex;
            }
        }
    }

    serviceClose(&dmntSrv);
    return buildId;
}

std::vector<uint64_t> getInstalledGameTids() {
    std::lock_guard lock(g_nacpMutex);
    std::vector<uint64_t> tids;
    if (!g_nacpInitialized) return tids;

    constexpr s32 PAGE_SIZE = 30;
    NsApplicationRecord records[PAGE_SIZE];
    s32 entryCount = 0;
    s32 offset = 0;

    while (true) {
        Result rc = nsListApplicationRecord(records, PAGE_SIZE, offset, &entryCount);
        if (R_FAILED(rc) || entryCount <= 0) break;

        entryCount = std::min(entryCount, PAGE_SIZE);

        for (s32 i = 0; i < entryCount; i++) {
            uint64_t appId = records[i].application_id;
            bool isBaseGame = format::appIdIsValid(appId);
            if (isBaseGame) tids.push_back(appId);
        }

        offset += entryCount;
    }

    return tids;
}

} // namespace gameNacp
