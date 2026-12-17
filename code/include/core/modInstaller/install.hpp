/**
 * ModInstaller - 公共类型、公共 API
 */

#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <functional>
#include <stop_token>
#include "common/modInfo.hpp"
#include "common/gameInfo.hpp"
#include "core/modGameType.hpp"

namespace ModInstaller {

// ============================================================================
// 公共类型
// ============================================================================

/** @brief 安装或卸载进度 */
struct Progress {
    bool cleaning = false;      // true 表示清理/回滚阶段
    int current;                // 当前已处理的文件序号（从 1 开始）
    int total;                  // 需要处理的文件总数
    std::string currentFile;    // 当前处理的文件路径
    int64_t bytesWritten;       // 当前文件已写入字节数
    int64_t bytesTotal;         // 当前文件总字节数
};

/** @brief 冲突处理策略 */
enum class ConflictPolicy {
    Ask,                 // Default: stop and report conflicts so UI can prompt user
    SkipExisting,        // Keep existing files on disk, install only non-conflicting files
    OverwriteWithBackup, // Back up conflicting files on disk and overwrite (restored on uninstall)
};

/** @brief 模组安装结果 */
struct InstallResult {
    bool success = false;       // 是否安装成功
    std::string errorFile;      // 失败时：出错的文件路径
    std::string errorMsg;       // 失败原因
    std::string conflictMod;    // CRC 冲突时，对方 mod 名称
    int conflictCount = 0;      // 冲突文件总数（ConflictPolicy::Ask 时用于弹窗提示）
    int mergedCount = 0;        // 自动合并的文件数（如 BotW RSTB）
    int skippedCount = 0;       // 跳过保留的冲突文件数
    int overwrittenCount = 0;   // 备份后替换的冲突文件数
    std::string codeModWarning; // Other code mods (exefs/subsdk*) already active for this game, e.g. "subsdk5 (Zonai Hookshot)"
    int coreTableConflictCount = 0; // conflicts on whole-game tables (TotK RSDB/Mals/GameDataList, BotW ActorInfo...)
    bool saltyNxRisk = false;         // mod adds a code module (subsdk / main.npdm) and SaltyNX injects into this game
    bool hasRuntimeMergeData = false; // incoming mod merges its own table entries at runtime (e.g. Zonai Fieldworks)
};

/** @brief 模组卸载结果 */
struct UninstallResult {
    bool success = false;       // 是否卸载成功
    std::string errorFile;      // 失败时：出错的文件路径
    std::string errorMsg;       // 失败原因
};

// ============================================================================
// 公共 API
// ============================================================================

/**
 * @brief 安装模组（自动识别 ZIP/目录）
 * @param mod 模组信息
 * @param game 游戏信息
 * @param modGameType 当前游戏的 MOD 适配类型
 * @param allMods 所有模组列表（用于冲突检测）
 * @param progressCb 进度回调
 * @param token 取消令牌
 * @return 模组安装结果
 */
InstallResult install(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, const std::vector<ModInfo>& allMods, std::function<void(const Progress&)> progressCb = nullptr, std::stop_token token = {}, ConflictPolicy policy = ConflictPolicy::Ask);

/**
 * @brief 卸载模组（自动识别 ZIP/目录）
 * @param mod 模组信息
 * @param game 游戏信息
 * @param modGameType 当前游戏的 MOD 适配类型
 * @param progressCb 进度回调
 * @return 模组卸载结果
 */
UninstallResult uninstall(const ModInfo& mod, const GameInfo& game, ModGameType modGameType, std::function<void(const Progress&)> progressCb = nullptr);

} // namespace ModInstaller
