/**
 * config - 全局常量配置
 * 路径、文件名等硬编码常量，集中管理
 */

#pragma once

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace config {

    // ── MOD路径 ──

    constexpr const char* modsRoot     = "/mods2/";
    constexpr const char* legacyModsRoot = "/mods";
    constexpr const char* gameInfoPath = "/mods2/gameInfo.json";
    constexpr const char* modInfoFile       = "/modInfo.json";
    constexpr const char* refCountFile      = "/modFileRefCount.json";
    constexpr const char* mhriseInstallMapFile = "/mhriseInstallMap.json";
    constexpr const char* dontStarveInstallMapFile = "/dontStarveInstallMap.json";
    constexpr const char* transitDir        = "/mods2/!temp_mods/";

    // ── 配置文件路径 ──

    constexpr const char* settingsPath       = "/config/NX-Mod-Manager/setting.json";
    constexpr const char* modShopDir          = "/config/NX-Mod-Manager/modShop/";
    constexpr const char* storeGameIconDir    = "/config/NX-Mod-Manager/modShop/gameIcons";
    constexpr const char* storeGameIconCachePath = "/config/NX-Mod-Manager/modShop/gameIconCache.json";
    constexpr const char* tidMapCachePath     = "/config/NX-Mod-Manager/modShop/tid_map.json";
    constexpr const char* tidMapEtagPath      = "/config/NX-Mod-Manager/modShop/tid_map.etag";
    constexpr const char* cucholixTidsCachePath = "/config/NX-Mod-Manager/modShop/cucholix_tids.json";
    constexpr const char* cucholixTidsEtagPath  = "/config/NX-Mod-Manager/modShop/cucholix_tids.etag";
    constexpr const char* appUpdateDir        = "/config/NX-Mod-Manager/appUpdate/";
    constexpr const char* logsDir             = "/config/NX-Mod-Manager/logs/";
    constexpr const char* conflictBackupDir   = "/config/NX-Mod-Manager/backups/";
    constexpr const char* sessionLogPath      = "/config/NX-Mod-Manager/logs/session.log";
    constexpr const char* previousSessionLogPath = "/config/NX-Mod-Manager/logs/previous_session.log";
    constexpr const char* previousSessionLogPath2 = "/config/NX-Mod-Manager/logs/previous_session_2.log";
    constexpr const char* logExportDir        = "/NX-Mod-Manager-Logs/";

    // ── 内置资源路径 ──

    constexpr const char* defaultGameIconResource = "img/game/defaultIconUp.jpg";
    constexpr const char* virtualGameIconResource = "img/game/addGame.png";
    constexpr const char* virtualGameIconKey      = "@res/img/game/addGame.png";

    // ── 网络与项目链接 ──

    constexpr const char* forkAuthor             = "Ezerkk";
    constexpr const char* projectGithubUrl       = "https://github.com/Ezerkk/NX-Mod-Manager-Reborn";
    constexpr const char* upstreamGithubUrl      = "https://github.com/TOM-BadEN/NX-Mod-Manager";
    constexpr const char* simpleModDownloaderUrl = "https://github.com/PoloNX/SimpleModDownloader";
    constexpr const char* simpleModManagerUrl    = "https://github.com/nadrino/SimpleModManager";
    constexpr const char* tidMapUrl              = "https://raw.githubusercontent.com/Ezerkk/NX-Mod-Manager-Reborn/main/data/tid_map.json";
    constexpr const char* cucholixTidsUrl        = "https://raw.githubusercontent.com/Ezerkk/NX-Mod-Manager-Reborn/main/data/cucholix_tids.json";
    constexpr const char* githubReleasesApiUrl   = "https://api.github.com/repos/Ezerkk/NX-Mod-Manager-Reborn/releases";
    constexpr const char* cheatsDbRepo           = "CostelaCNX/switch-cheats-db";
    constexpr const char* cheatsDbBranch         = "master";
    constexpr const char* cheatsDbGithubUrl      = "https://github.com/CostelaCNX/switch-cheats-db";
    constexpr const char* cheatsDbMirrorRepo     = "sthetix/nx-cheats-db";
    constexpr const char* cheatsDbMirrorBranch   = "main";
    constexpr const char* cheatsDbMirrorGithubUrl = "https://github.com/sthetix/nx-cheats-db";
    constexpr const char* cucholixRepo           = "cucholix/NX-IPS-romfs-compilation";
    constexpr const char* cucholixBranch         = "main";
    constexpr const char* cucholixGithubUrl      = "https://github.com/cucholix/NX-IPS-romfs-compilation";
    constexpr const char* theboy181Repo          = "theboy181/switch-ptchtxt-mods";
    constexpr const char* theboy181Branch        = "main";
    constexpr const char* theboy181GithubUrl     = "https://github.com/theboy181/switch-ptchtxt-mods";
    constexpr const char* kenjiNxRepo            = "Kenji-NX/switch-pchtxt-mods";
    constexpr const char* kenjiNxBranch          = "main";
    constexpr const char* kenjiNxGithubUrl       = "https://github.com/Kenji-NX/switch-pchtxt-mods";
    constexpr const char* stevensNdRepo          = "StevensND/switch-port-mods";
    constexpr const char* stevensNdBranch        = "main";
    constexpr const char* stevensNdGithubUrl     = "https://github.com/StevensND/switch-port-mods";
    constexpr const char* stevensNdUnrealRepo    = "StevensND/ue4-emuswitch-60fps";
    constexpr const char* stevensNdUnrealBranch  = "main";
    constexpr const char* stevensNdUnrealGithubUrl = "https://github.com/StevensND/ue4-emuswitch-60fps";

    // ── 文件类型 ──

    inline const std::vector<std::string> modFileExts = {".zip"};

    // ── 运行时状态 ──

    inline char s_nroPath[512] = {0};
    inline std::atomic<bool> s_appExiting{false};
    inline void setNroPath(const char* path) { if (path) std::strncpy(s_nroPath, path, sizeof(s_nroPath) - 1); }
    inline const char* getNroPath() { return s_nroPath; }
    inline bool isAppExiting() { return s_appExiting.load(std::memory_order_acquire); }
    inline void setAppExiting(bool exiting) { s_appExiting.store(exiting, std::memory_order_release); }

} // namespace config
