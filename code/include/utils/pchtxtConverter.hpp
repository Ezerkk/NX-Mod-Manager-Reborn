/**
 * PchtxtConverter - pchtxt 文本补丁转 IPS32 二进制
 */

#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace PchtxtConverter {

/** @brief One converted NSO module (one @nsobid section of a pchtxt file) */
struct Module {
    std::string nsobid;            // Upper-case NSO Build ID (output file stem)
    std::vector<uint8_t> ipsData;  // IPS32 payload for this module
    int patchCount = 0;            // Number of patch records written
};

/** @brief pchtxt 转换结果 */
struct Result {
    bool success = false;        // 是否转换成功
    std::string errorMsg;        // 失败时的错误原因
    std::string nsobid;          // 解析到的 NSO Build ID（即输出文件名）— first module, kept for compatibility
    std::vector<uint8_t> ipsData; // 生成的 IPS32 二进制数据 — first module, kept for compatibility
    std::vector<Module> modules; // Every @nsobid section that produced at least one patch
    int skippedLines = 0;        // Malformed patch lines that were ignored instead of aborting the whole file
};

/**
 * @brief 解析 pchtxt 文件并生成 IPS32 二进制数据
 * - 从首行提取 @nsobid 作为输出文件名（支持同一文件内多个 @nsobid 段）
 * - 解析所有 @enabled 状态下的补丁行（字节模式和字符串模式）
 * - 文件中完全没有 @enabled/@disabled 时，补丁行默认视为启用
 * - 支持 @flag offset_shift 偏移补偿
 * - 单行格式错误会被跳过并计数；只有完全没有有效补丁时才返回错误
 * - 超过 64 KiB 的补丁数据会被拆分为多条 IPS32 记录
 * - 调用方负责将 ipsData 写入目标路径（如 exefs_patches/{mod名}/{nsobid}.ips）
 * @param data pchtxt 文件数据指针
 * @param size 数据大小
 * @return pchtxt 转换结果
 */
Result convert(const void* data, size_t size);

/**
 * @brief Concatenate the records of two IPS32 payloads (both must be valid "IPS32...EEOF" blobs)
 * @param base Existing IPS32 payload
 * @param extra IPS32 payload to append (its records win on overlapping offsets, as they are applied later)
 * @param out Merged IPS32 payload
 * @return false if either input is not a valid IPS32 blob
 */
bool mergeIps32(const std::vector<uint8_t>& base, const std::vector<uint8_t>& extra, std::vector<uint8_t>& out);

} // namespace PchtxtConverter
