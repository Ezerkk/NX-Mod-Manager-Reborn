/**
 * patchRepoPath - Turns a file path of a community patch repository into game / mod / version (GPL-2.0)
 *
 * Supports the folder layouts of:
 *  - Kenji-NX/switch-pchtxt-mods:       <Game>/<TID>/<Mod>[/<Option>]/exefs/<version>.pchtxt
 *  - StevensND/switch-port-mods and
 *    StevensND/ue4-emuswitch-60fps:     <Game>/[Region ][<TID>]/<Mod>[/...]/<file>.pchtxt|.zip|.ips
 */

#pragma once

#include <string>
#include <vector>

struct PatchRepoPath {
    bool valid = false;
    std::string gameName;
    std::string tid;          // 16-char uppercase base Title ID
    std::string modName;
    std::string gameVersion;  // Without the "v" prefix; empty when the author does not state it
    bool switchBuild = false; // The author published this file specifically for real Switch hardware
};

/** @brief Parse a repository-relative path; valid is false for files that are not installable mods */
PatchRepoPath parsePatchRepoPath(const std::string& relPath);

/**
 * @brief True when a patch was made for another version of the game.
 *        Unknown versions never differ, and "1.12" counts as "1.1.2" (authors and Nintendo write them differently).
 */
bool patchVersionDiffers(const std::string& patchVersion, const std::string& gameVersion);

/**
 * @brief For mods shipping one <version>.pchtxt per game version: the versions they cover when the installed one is missing
 * @return "1.1.0, 1.1.1"; empty when the installed version is covered or cannot be told
 */
std::string patchVersionsWithoutGame(const std::vector<std::string>& paths, const std::string& gameVersion);
