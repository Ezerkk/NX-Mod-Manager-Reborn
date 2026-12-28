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
