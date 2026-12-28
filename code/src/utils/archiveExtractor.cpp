/**
 * ArchiveExtractor - Clean-room streaming libarchive extraction implementation (GPL-2.0)
 *
 * Zero C++ exceptions, RAII handle cleanup, 128 KB fixed chunk buffer for Switch
 * Applet Mode RAM safety, plus automatic Switch layout normalization (ARCropolis,
 * Unreal Engine Switch .pak / Content/Paks, bare Nintendo Switch romfs roots,
 * and multi-variant collision deduplication).
 */

#include "utils/archiveExtractor.hpp"
#include "core/modInstaller/targetStrategy.hpp"
#include "utils/fsHelper.hpp"
#include "utils/textClean.hpp"
#include "utils/zipReader.hpp"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <borealis/core/i18n.hpp>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace archiveExtractor {

namespace {

constexpr size_t EXTRACT_CHUNK_BYTES = 128 * 1024;
constexpr const char* SMASH_ULTIMATE_TID = "01006A800016E000";

struct ArchiveReadGuard {
    struct archive* ptr = nullptr;
    ArchiveReadGuard() : ptr(archive_read_new()) {}
    ~ArchiveReadGuard() {
        if (ptr) archive_read_free(ptr);
    }
    ArchiveReadGuard(const ArchiveReadGuard&) = delete;
    ArchiveReadGuard& operator=(const ArchiveReadGuard&) = delete;
};

struct FileCloseGuard {
    std::FILE* fp = nullptr;
    explicit FileCloseGuard(std::FILE* f) : fp(f) {}
    ~FileCloseGuard() {
        if (fp) std::fclose(fp);
    }
    FileCloseGuard(const FileCloseGuard&) = delete;
    FileCloseGuard& operator=(const FileCloseGuard&) = delete;
};

std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string toUpperCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return out;
}

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (str.size() < suffix.size()) return false;
    size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool isArcropolisMarker(const std::string& entryName) {
    std::string lower = toLowerCopy(entryName);
    return lower == "fighter" || lower == "stage" || lower == "ui" ||
           lower == "sound" || lower == "effect" || lower == "camera" ||
           lower == "assist" || lower == "item" || lower == "pokemon" ||
           lower == "prebuilt" || lower == "stream;" ||
           lower == "config.json" || lower == "info.toml";
}

bool isPcOnlyFile(const std::string& relPath) {
    std::string low = toLowerCopy(relPath);
    for (char& c : low) if (c == '\\') c = '/';
    if (endsWithIgnoreCase(low, ".exe") || endsWithIgnoreCase(low, ".dll") ||
        endsWithIgnoreCase(low, ".msi") || endsWithIgnoreCase(low, ".bat") ||
        endsWithIgnoreCase(low, ".cmd") || endsWithIgnoreCase(low, ".asi") ||
        endsWithIgnoreCase(low, ".vpk") || endsWithIgnoreCase(low, ".wua") ||
        endsWithIgnoreCase(low, ".cia") || endsWithIgnoreCase(low, ".3dsx") ||
        endsWithIgnoreCase(low, ".uplugin") ||
        endsWithIgnoreCase(low, "-windows.pak") || endsWithIgnoreCase(low, "-windows.ucas") ||
        endsWithIgnoreCase(low, "-windows.utoc") || endsWithIgnoreCase(low, "_windows.pak") ||
        endsWithIgnoreCase(low, "_windows.ucas") || endsWithIgnoreCase(low, "_windows.utoc")) {
        return true;
    }
    if (low.find("bepinex/") != std::string::npos ||
        low.find("melonloader/") != std::string::npos ||
        low.find("reframework/") != std::string::npos ||
        low.find("ue4ss/") != std::string::npos ||
        low.find("binaries/win64") != std::string::npos ||
        low.find("binaries/win32") != std::string::npos ||
        low.find("paks/windows/") != std::string::npos ||
        low.find("windowsnoeditor") != std::string::npos ||
        low.find("-win64") != std::string::npos ||
        low.find("_win64") != std::string::npos ||
        low.find("scripts/main.lua") != std::string::npos) {
        return true;
    }
    return false;
}

bool isSwitchAssetExtension(const std::string& fileName) {
    std::string low = toLowerCopy(fileName);
    auto dot = low.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = low.substr(dot);
    static const std::unordered_set<std::string> kExts = {
        ".szs", ".bars", ".bfres", ".bntx", ".byaml", ".byml", ".sarc", ".zs",
        ".bfstm", ".bfwav", ".bfsar", ".bfgrp", ".bwav", ".pack", ".bcsv",
        ".msbt", ".trpak", ".gfpak", ".cpk", ".pak", ".ucas", ".utoc",
        ".bflyt", ".bflan", ".bflim", ".ptcl", ".bgenv", ".kcl", ".bdat",
        ".arc", ".awb", ".acb", ".uasset", ".uexp", ".bnsh", ".nus3audio",
        ".prc", ".lzs", ".usm", ".narc", ".sbfres", ".sbactorpack",
        ".sbeventpack", ".sbmapopen", ".bgyml", ".ainb", ".asb", ".rstbl",
        ".zstd", ".bin", ".dat", ".bd", ".nutexb", ".numdlb", ".numshb",
        ".trmbf", ".trmdl", ".trmsh", ".trmtr", ".trmmt", ".trskl", ".trpfd",
        ".trpfs", ".trpokecfg"
    };
    return kExts.count(ext) > 0;
}

bool isKnownSwitchRomfsDir(const std::string& dirName) {
    std::string low = toLowerCopy(dirName);
    static const std::unordered_set<std::string> kDirs = {
        // Mario Kart 8 Deluxe
        "driver", "kart", "course", "audio", "ui", "racecommon", "mapobj",
        // Zelda BOTW / TOTK / Wonder / Splatoon / Nintendo EPD
        "actor", "model", "pack", "map", "event", "sound", "shader", "banc",
        "mals", "rsdb", "system", "layout", "effect", "stage", "sky", "terrain",
        "tex", "texture", "textures", "param", "message", "msg", "font", "movie",
        // Super Mario Odyssey
        "objectdata", "stagedata", "localizeddata", "layoutdata", "sounddata",
        "systemdata", "effectdata", "shaderdata", "moviedata",
        // Animal Crossing: New Horizons
        "bcsv", "eventflow",
        // Pokemon / Legends Z-A / Unity / RPGs
        "arc", "world", "pokemon", "ik_pokemon", "ik_chara", "avalon",
        "codex_shop", "chara_data", "streamingassets", "data", "bin", "chr",
        "menu", "stream", "cpk", "rom", "base", "battle", "field", "chara",
        "common", "script", "scripts", "config", "camera", "env", "light"
    };
    return kDirs.count(low) > 0;
}

bool isIgnoredHelperDirName(const std::string& dirName) {
    std::string low = toLowerCopy(dirName);
    return low == "icons" || low == "icon" || low == "ui textures" ||
           low == "screenshots" || low == "preview" || low == "previews" ||
           low == "docs" || low == "readme" || low == "source" || low == "src" ||
           low == "prefetch";
}

/** @brief Return relative UE4/UE5 ~mods path inside romfs for known Unreal Switch Title IDs */
const char* knownUnrealModsRelPath(const std::string& upperTid) {
    if (upperTid == "0100A250097F0000") return "romfs/RED/Content/Paks/~mods";          // Dragon Ball FighterZ
    if (upperTid == "010035F022078000") return "romfs/SparkingZERO/Content/Paks/~mods"; // Dragon Ball: Sparking! ZERO
    if (upperTid == "010063B012DC6000") return "romfs/Project/Content/Paks/~mods";      // Shin Megami Tensei V
    if (upperTid == "0100B870126CE000") return "romfs/Project/Content/Paks/~mods";      // Shin Megami Tensei V (EU/JP)
    if (upperTid == "010069C01AB82000") return "romfs/Project/Content/Paks/~mods";      // Shin Megami Tensei V: Vengeance
    if (upperTid == "0100B7C00933A000") return "romfs/Carrot/Content/Paks/~mods";       // Pikmin 4
    if (upperTid == "01006000040C2000") return "romfs/Yoshi/Content/Paks/~mods";        // Yoshi's Crafted World
    if (upperTid == "01007A3009184000") return "romfs/Peach/Content/Paks/~mods";        // Princess Peach: Showtime!
    return nullptr;
}

/** @brief Lower score = more likely the default/primary variant when an archive bundles multiple variants */
int variantPriorityScore(const std::string& name) {
    std::string low = toLowerCopy(name);
    int score = static_cast<int>(low.size());
    auto penalize = [&](const char* kw, int pts) {
        if (low.find(kw) != std::string::npos) score += pts;
    };
    penalize("optional", 200);
    penalize("alt", 120);
    penalize("extra", 150);
    penalize("bonus", 150);
    penalize("name change", 80);
    penalize("no ", 60);
    penalize("old", 200);
    penalize("backup", 250);
    penalize("legacy", 200);
    penalize("unused", 250);
    penalize("no_processed", 300);
    penalize("unprocessed", 300);
    penalize("beta", 120);
    penalize("test", 150);
    penalize("ex ", 40);
    penalize("hg ", 40);
    penalize("(", 20);
    // Builds packaged for emulators / PC ports: same files at best, emulator-only tweaks at worst
    for (const char* emu : {"emulator", "yuzu", "ryujinx", "ryubing", "suyu", "sudachi", "citron", "eden", "recomp"}) {
        if (low.find(emu) != std::string::npos) {
            score += 250;
            break;
        }
    }
    // Console layouts win ties ("Switch/atmosphere/...", "Hardware", "Console")
    for (const char* hw : {"switch", "atmosphere", "hardware", "console"}) {
        if (low.find(hw) != std::string::npos) {
            score -= 150;
            break;
        }
    }
    return score;
}

struct DirScanSummary {
    bool hasInstallable = false;
    bool hasTargetCollision = false;
    bool hasPcOnly = false;
    std::vector<std::string> allRelFiles;
};

DirScanSummary inspectDirInstallability(const std::string& rootDir, const std::string& gameTid) {
    DirScanSummary summary;
    std::unordered_set<std::string> seenTargets;
    bool hasManifestYml = false;
    bool hasMetaYml = false;
    bool hasBcmlLogs = false;
    std::vector<std::string> stack;
    stack.push_back(rootDir);
    const size_t baseLen = rootDir.size();

    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;

        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& entry : batch) {
                if (!entry.name.empty() && entry.name[0] == '.') continue;
                std::string full = cur + "/" + entry.name;
                std::string rel = full.substr(baseLen + 1);

                if (!entry.isFile) {
                    stack.push_back(std::move(full));
                    continue;
                }

                std::string lowRel = toLowerCopy(rel);
                if (lowRel == "manifest.yml" || endsWithIgnoreCase(lowRel, "/manifest.yml")) hasManifestYml = true;
                if (lowRel == "meta.yml" || endsWithIgnoreCase(lowRel, "/meta.yml")) hasMetaYml = true;
                if (lowRel.find("logs/rstb.json") != std::string::npos ||
                    lowRel.find("logs/actorinfo.yml") != std::string::npos ||
                    lowRel.find("logs/texts.json") != std::string::npos ||
                    lowRel.find("logs/gamedata.yml") != std::string::npos ||
                    lowRel.find("logs/savedata.yml") != std::string::npos ||
                    lowRel.find("logs/packs.json") != std::string::npos ||
                    lowRel.find("logs/deepmerge.aamp") != std::string::npos ||
                    lowRel.find("logs/shop.aamp") != std::string::npos) {
                    hasBcmlLogs = true;
                }

                if (isPcOnlyFile(rel)) summary.hasPcOnly = true;
                summary.allRelFiles.push_back(rel);

                if (endsWithIgnoreCase(rel, ".pchtxt")) {
                    summary.hasInstallable = true;
                    continue;
                }
                std::string target = ModInstaller::targets::buildTargetPath(rel, gameTid);
                if (!target.empty()) {
                    summary.hasInstallable = true;
                    if (!seenTargets.insert(toLowerCopy(target)).second) {
                        summary.hasTargetCollision = true;
                    }
                }
            }
        }
    }
    if ((hasManifestYml && hasMetaYml) || hasBcmlLogs) {
        summary.hasPcOnly = true;
    }
    return summary;
}

bool dirHasSwitchAssets(const std::string& dirPath) {
    std::vector<std::string> stack;
    stack.push_back(dirPath);
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;

        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& entry : batch) {
                if (!entry.name.empty() && entry.name[0] == '.') continue;
                std::string full = cur + "/" + entry.name;
                if (!entry.isFile) {
                    stack.push_back(std::move(full));
                } else if (isPcOnlyFile(full)) {
                    return false;
                } else if (isSwitchAssetExtension(entry.name)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/** @brief Folder names that ARE the install layout (never a "variant" that may be dropped) */
bool isStructuralDirName(const std::string& name) {
    std::string low = toLowerCopy(name);
    if (low == "romfs" || low == "romfslite" || low == "exefs" || low == "exefs_patches" ||
        low == "nro_patches" || low == "cheats" || low == "atmosphere" || low == "contents" ||
        low == "ultimate" || low == "titles") {
        return true;
    }
    if (low.size() == 16) {
        for (char c : low) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        }
        return true; // bare Title ID folder (contents/<TID>/...)
    }
    return false;
}

/** @brief Read the "@nsobid-<hex>" build id of a pchtxt file (first 8 KiB only) */
std::string peekPchtxtNsobid(const std::string& path) {
    FileCloseGuard fp(std::fopen(path.c_str(), "rb"));
    if (!fp.fp) return {};
    char buf[8192];
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp.fp);
    buf[n] = '\0';
    std::string text = toLowerCopy(std::string(buf, n));
    size_t pos = text.find("@nsobid-");
    if (pos == std::string::npos) return {};
    pos += 8;
    std::string id;
    while (pos < text.size() && std::isxdigit(static_cast<unsigned char>(text[pos])) && id.size() < 64) {
        id.push_back(text[pos++]);
    }
    return id;
}

/**
 * @brief Collect the normalized install targets of every file below dir.
 *        relPrefix is prepended so structural folders (romfs/, exefs/...) keep their keyword.
 *        pchtxt files collide by NSO build id, because two pchtxt for the same build would be merged.
 */
void collectTargetKeys(const std::string& dir, const std::string& relPrefix, const std::string& gameTid,
                       std::unordered_set<std::string>& out, int* fileCount = nullptr) {
    std::vector<std::pair<std::string, std::string>> stack; // abs, rel
    stack.push_back({dir, relPrefix});
    while (!stack.empty()) {
        auto [cur, rel] = std::move(stack.back());
        stack.pop_back();
        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;
        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& e : batch) {
                if (e.name.empty() || e.name[0] == '.') continue;
                std::string abs = cur + "/" + e.name;
                std::string childRel = rel.empty() ? e.name : rel + "/" + e.name;
                if (!e.isFile) {
                    stack.push_back({std::move(abs), std::move(childRel)});
                    continue;
                }
                if (endsWithIgnoreCase(e.name, ".pchtxt")) {
                    std::string id = peekPchtxtNsobid(abs);
                    out.insert("pchtxt:" + (id.empty() ? toLowerCopy(e.name) : id));
                    if (fileCount) ++*fileCount;
                    continue;
                }
                std::string target = ModInstaller::targets::buildTargetPath(childRel, gameTid);
                if (!target.empty()) {
                    out.insert(toLowerCopy(target));
                    if (fileCount) ++*fileCount;
                }
            }
        }
    }
}

bool setsIntersect(const std::unordered_set<std::string>& a, const std::unordered_set<std::string>& b) {
    const auto& small = a.size() <= b.size() ? a : b;
    const auto& large = a.size() <= b.size() ? b : a;
    for (const auto& k : small) {
        if (large.count(k)) return true;
    }
    return false;
}

/** @brief Parse "1.6", "v1.9.0", "ver1.2" tokens from free text (skips scale factors like "1.5x") */
std::vector<std::vector<int>> extractVersionTokens(const std::string& text) {
    std::vector<std::vector<int>> tokens;
    const std::string low = toLowerCopy(text);
    size_t i = 0;
    while (i < low.size()) {
        if (!std::isdigit(static_cast<unsigned char>(low[i])) ||
            (i > 0 && (std::isdigit(static_cast<unsigned char>(low[i - 1])) || low[i - 1] == '.'))) {
            ++i;
            continue;
        }
        std::vector<int> parts;
        size_t j = i;
        while (j < low.size()) {
            size_t start = j;
            int value = 0;
            while (j < low.size() && std::isdigit(static_cast<unsigned char>(low[j])) && j - start < 4) {
                value = value * 10 + (low[j] - '0');
                ++j;
            }
            if (j == start) break;
            parts.push_back(value);
            if (j + 1 < low.size() && low[j] == '.' && std::isdigit(static_cast<unsigned char>(low[j + 1]))) {
                ++j;
                continue;
            }
            break;
        }
        bool scaleFactor = j < low.size() && (low[j] == 'x' || low[j] == '%');
        if (parts.size() >= 2 && parts.size() <= 4 && !scaleFactor) tokens.push_back(std::move(parts));
        i = std::max(j, i + 1);
    }
    return tokens;
}

} // namespace

int versionAffinity(const std::string& text, const std::string& localVersion) {
    auto localTokens = extractVersionTokens(localVersion);
    if (localTokens.empty()) return 0;
    const auto& local = localTokens.front();
    auto tokens = extractVersionTokens(text);
    bool mentionsOther = false;
    for (const auto& t : tokens) {
        // Only numbers sharing the game's major version are treated as game versions;
        // "v2.1" in a file name is far more likely the mod's own version.
        if (t.empty() || t[0] != local[0]) continue;
        bool match = true;
        for (size_t k = 0; k < t.size(); ++k) {
            int b = k < local.size() ? local[k] : 0; // "1.6" matches local "1.6.0"
            if (t[k] != b) {
                match = false;
                break;
            }
        }
        if (match) return 1;
        mentionsOther = true;
    }
    return mentionsOther ? -1 : 0;
}

namespace {

int variantChoiceScore(const std::string& name, const std::string& versionHint) {
    int score = variantPriorityScore(name);
    int affinity = versionAffinity(name, versionHint);
    if (affinity > 0) score -= 500;
    else if (affinity < 0) score += 300;
    return score;
}

/** @brief Delete files of the structural base folders whose install target is overridden by the chosen variant */
void removeOverriddenBaseFiles(const std::string& parent, const std::vector<std::string>& structuralDirs,
                               const std::unordered_set<std::string>& chosenTargets, const std::string& gameTid) {
    for (const auto& sd : structuralDirs) {
        std::vector<std::pair<std::string, std::string>> stack;
        stack.push_back({parent + "/" + sd, sd});
        while (!stack.empty()) {
            auto [cur, rel] = std::move(stack.back());
            stack.pop_back();
            auto items = fs::listItems(cur);
            for (const auto& e : items) {
                if (e.name.empty() || e.name[0] == '.') continue;
                std::string abs = cur + "/" + e.name;
                std::string childRel = rel + "/" + e.name;
                if (!e.isFile) {
                    stack.push_back({std::move(abs), std::move(childRel)});
                    continue;
                }
                std::string key;
                if (endsWithIgnoreCase(e.name, ".pchtxt")) {
                    std::string id = peekPchtxtNsobid(abs);
                    key = "pchtxt:" + (id.empty() ? toLowerCopy(e.name) : id);
                } else {
                    std::string target = ModInstaller::targets::buildTargetPath(childRel, gameTid);
                    if (!target.empty()) key = toLowerCopy(target);
                }
                if (!key.empty() && chosenTargets.count(key)) fs::deleteFile(abs);
            }
        }
    }
}

/**
 * @brief Find a folder level whose sibling sub-folders install colliding files (i.e. alternative
 *        versions of the same mod such as "For 1.6.0/" vs "For 1.9.0/", "Normal/" vs "Name Change/").
 *        Structural folders (romfs/, exefs/, contents/...) at that level form the "base" option and are
 *        never offered for deletion; non-colliding extra folders (add-ons) are left untouched.
 */
bool findVariantChoiceImpl(const std::string& extractDir, const std::string& gameTid,
                           const std::string& versionHint, VariantChoice& out) {
    std::string cur = extractDir;
    std::string curRel;
    for (int depth = 0; depth < 5; ++depth) {
        auto entries = fs::listItems(cur);
        std::vector<std::string> structural;
        std::vector<std::string> others;
        for (const auto& e : entries) {
            if (e.isFile || e.name.empty() || e.name[0] == '.') continue;
            if (isStructuralDirName(e.name)) structural.push_back(e.name);
            else if (!isIgnoredHelperDirName(e.name)) others.push_back(e.name);
        }
        if (structural.empty() && others.empty()) return false;

        // Transparent single wrapper folder ("ModName/...") → descend
        if (structural.empty() && others.size() == 1) {
            curRel = curRel.empty() ? others[0] : curRel + "/" + others[0];
            cur += "/" + others[0];
            continue;
        }

        std::unordered_set<std::string> baseTargets;
        for (const auto& sd : structural) collectTargetKeys(cur + "/" + sd, sd, gameTid, baseTargets);

        struct Candidate {
            std::string name;
            std::unordered_set<std::string> targets;
            int files = 0;
        };
        std::vector<Candidate> candidates;
        for (const auto& name : others) {
            Candidate c;
            c.name = name;
            collectTargetKeys(cur + "/" + name, "", gameTid, c.targets, &c.files);
            if (!c.targets.empty()) candidates.push_back(std::move(c));
        }

        std::vector<size_t> colliding;
        for (size_t i = 0; i < candidates.size(); ++i) {
            bool hit = setsIntersect(candidates[i].targets, baseTargets);
            for (size_t j = 0; !hit && j < candidates.size(); ++j) {
                if (i != j && setsIntersect(candidates[i].targets, candidates[j].targets)) hit = true;
            }
            if (hit) colliding.push_back(i);
        }

        if (colliding.empty()) {
            // No collision at this level: maybe it is nested inside one single variant folder
            if (structural.empty() && candidates.size() == 1) {
                curRel = curRel.empty() ? candidates[0].name : curRel + "/" + candidates[0].name;
                cur += "/" + candidates[0].name;
                continue;
            }
            return false;
        }

        out = VariantChoice{};
        out.parentRel = curRel;
        out.structuralDirs = structural;
        out.hasBase = !baseTargets.empty();
        if (out.hasBase) {
            VariantOption base;
            base.label = brls::getStr("other/installer/variantBase");
            base.fileCount = static_cast<int>(baseTargets.size());
            out.options.push_back(std::move(base));
        }
        for (size_t idx : colliding) {
            VariantOption opt;
            opt.label = candidates[idx].name;
            opt.relPath = candidates[idx].name;
            opt.fileCount = candidates[idx].files;
            out.options.push_back(std::move(opt));
        }
        if (out.options.size() < 2) return false;

        // Recommend: base folder when present (it is what the author ships by default), unless a
        // variant explicitly targets the installed game version; otherwise the cleanest variant name.
        size_t best = 0;
        int bestScore = std::numeric_limits<int>::max();
        for (size_t i = 0; i < out.options.size(); ++i) {
            const auto& o = out.options[i];
            // The base layout is the author's default; only an explicit match with the installed
            // game version (score <= -490) can beat it.
            int sc = o.relPath.empty() ? -100 : variantChoiceScore(o.relPath, versionHint);
            if (sc < bestScore) {
                bestScore = sc;
                best = i;
            }
        }
        out.options[best].recommended = true;
        out.recommendedIndex = best;
        return true;
    }
    return false;
}

bool applyVariantChoiceImpl(const std::string& extractDir, const std::string& gameTid,
                            const VariantChoice& choice, size_t index) {
    if (index >= choice.options.size()) return false;
    std::string parent = choice.parentRel.empty() ? extractDir : extractDir + "/" + choice.parentRel;
    const auto& chosen = choice.options[index];

    for (size_t i = 0; i < choice.options.size(); ++i) {
        if (i == index || choice.options[i].relPath.empty()) continue;
        fs::removeDirAll(parent + "/" + choice.options[i].relPath);
    }

    // A variant chosen over the base replaces the base files it overrides (keeps the rest of the base)
    if (!chosen.relPath.empty() && choice.hasBase) {
        std::unordered_set<std::string> chosenTargets;
        collectTargetKeys(parent + "/" + chosen.relPath, "", gameTid, chosenTargets);
        removeOverriddenBaseFiles(parent, choice.structuralDirs, chosenTargets, gameTid);
    }
    return true;
}

/** @brief Resolve every colliding variant group automatically (recommended option), deepest-first safe loop */
bool resolveMultiVariantCollisions(const std::string& rootDir, const std::string& gameTid, const std::string& versionHint) {
    bool changed = false;
    for (int round = 0; round < 4; ++round) {
        VariantChoice choice;
        if (!findVariantChoiceImpl(rootDir, gameTid, versionHint, choice)) break;
        applyVariantChoiceImpl(rootDir, gameTid, choice, choice.recommendedIndex);
        changed = true;
    }
    return changed;
}

bool isNestedArchiveName(const std::string& name) {
    return endsWithIgnoreCase(name, ".zip") || endsWithIgnoreCase(name, ".rar") || endsWithIgnoreCase(name, ".7z");
}

/** @brief ".part2.rar" / ".part02.rar" style volumes beyond the first one */
bool isSecondaryRarVolume(const std::string& name) {
    std::string low = toLowerCopy(name);
    size_t p = low.rfind(".part");
    if (p == std::string::npos || !endsWithIgnoreCase(low, ".rar")) return false;
    size_t q = p + 5;
    int num = 0;
    bool digits = false;
    while (q < low.size() && std::isdigit(static_cast<unsigned char>(low[q]))) {
        num = num * 10 + (low[q] - '0');
        digits = true;
        ++q;
    }
    return digits && num > 1;
}

std::string rarVolumeStem(const std::string& name) {
    std::string low = toLowerCopy(name);
    size_t p = low.rfind(".part");
    return p == std::string::npos ? low : low.substr(0, p);
}

/** @brief Remove all non-dot children of dir except the specified keepName */
void cleanupNonDotEntriesExcept(const std::string& dir, const std::string& keepName) {
    std::string keepLow = toLowerCopy(keepName);
    auto entries = fs::listItems(dir);
    for (const auto& e : entries) {
        if (e.name.empty() || e.name[0] == '.') continue;
        if (toLowerCopy(e.name) == keepLow) continue;
        std::string full = dir + "/" + e.name;
        if (e.isFile) fs::deleteFile(full);
        else fs::removeDirAll(full);
    }
}

/** @brief Wrap Unreal Engine <Proj>/Content/Paks/... (missing romfs/) into romfs/<Proj>/... */
bool tryWrapUnrealContentPaks(const std::string& extractDir, const std::string& gameTid) {
    // Search up to 3 levels deep for a folder containing Content/Paks
    struct Candidate {
        std::string projPath;
        std::string projName;
    };
    std::vector<Candidate> found;

    std::vector<std::pair<std::string, int>> stack;
    stack.push_back({extractDir, 0});
    while (!stack.empty()) {
        auto [cur, depth] = stack.back();
        stack.pop_back();
        if (depth > 3) continue;

        auto items = fs::listItems(cur);
        for (const auto& e : items) {
            if (e.isFile || e.name.empty() || e.name[0] == '.') continue;
            std::string child = cur + "/" + e.name;
            if (toLowerCopy(e.name) == "content") {
                // Check if Content contains Paks with at least one non-PC .pak/.ucas/.utoc
                auto subItems = fs::listItems(child);
                for (const auto& se : subItems) {
                    if (!se.isFile && toLowerCopy(se.name) == "paks") {
                        auto slash = cur.rfind('/');
                        std::string projName = (slash == std::string::npos) ? "" : cur.substr(slash + 1);
                        if (!projName.empty() && cur != extractDir && dirHasSwitchAssets(child + "/" + se.name)) {
                            found.push_back({cur, projName});
                        }
                    }
                }
            } else {
                stack.push_back({child, depth + 1});
            }
        }
    }

    if (found.empty()) return false;

    // Pick best candidate if multiple variants exist
    size_t bestIdx = 0;
    int bestScore = variantPriorityScore(found[0].projPath);
    for (size_t i = 1; i < found.size(); ++i) {
        int sc = variantPriorityScore(found[i].projPath);
        if (sc < bestScore) {
            bestScore = sc;
            bestIdx = i;
        }
    }

    std::string stageDir = extractDir + "/.nxmm_stage_ue";
    fs::removeDirAll(stageDir);
    if (!fs::ensureDir(stageDir + "/romfs")) return false;

    if (!fs::moveDir(found[bestIdx].projPath, stageDir + "/romfs/" + found[bestIdx].projName)) {
        fs::removeDirAll(stageDir);
        return false;
    }

    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_ue");
    bool ok = fs::moveDir(stageDir + "/romfs", extractDir + "/romfs");
    fs::removeDirAll(stageDir);
    return ok && inspectDirInstallability(extractDir, gameTid).hasInstallable;
}

/** @brief Wrap bare Unreal Engine Switch .pak mods (e.g., DBFZ pakchunk0-Switch.pak) into romfs/<Proj>/Content/Paks/~mods/ */
bool tryWrapBareUnrealPak(const std::string& extractDir, const std::string& upperTid, const std::string& modDirName) {
    const char* ueRel = knownUnrealModsRelPath(upperTid);
    if (!ueRel) return false;

    struct PakEntry {
        std::string parentDir;
        std::string parentLabel;
        std::string fileName;
    };
    std::vector<PakEntry> paks;

    std::vector<std::string> stack;
    stack.push_back(extractDir);
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();

        fs::DirReader reader;
        if (reader.open(cur) != 0) continue;

        std::vector<fs::DirEntry> batch;
        while (reader.read(batch) == 0 && !batch.empty()) {
            for (const auto& entry : batch) {
                if (entry.name.empty() || entry.name[0] == '.') continue;
                std::string full = cur + "/" + entry.name;
                if (!entry.isFile) {
                    stack.push_back(std::move(full));
                    continue;
                }
                if (endsWithIgnoreCase(entry.name, ".pak") && !isPcOnlyFile(full)) {
                    // For mixed PC/Switch UE5 games (like Sparking! ZERO), require explicit "-switch" marker on bare .pak files
                    if (upperTid == "010035F022078000" && toLowerCopy(entry.name).find("-switch") == std::string::npos) {
                        continue;
                    }
                    std::string label = (cur == extractDir) ? "" : cur.substr(extractDir.size() + 1);
                    paks.push_back({cur, label, entry.name});
                }
            }
        }
    }

    if (paks.empty()) return false;

    // Detect if multiple variant folders contain .pak files with the same filename (e.g. Time Chamber vs Time Chamber (Name Change))
    std::unordered_set<std::string> seenPakNames;
    bool hasDuplicatePakName = false;
    for (const auto& p : paks) {
        if (!seenPakNames.insert(toLowerCopy(p.fileName)).second) {
            hasDuplicatePakName = true;
            break;
        }
    }

    std::vector<PakEntry> selected;
    if (hasDuplicatePakName) {
        // Pick primary variant directory
        std::string bestDir = paks[0].parentDir;
        int bestScore = variantPriorityScore(paks[0].parentLabel);
        for (size_t i = 1; i < paks.size(); ++i) {
            int sc = variantPriorityScore(paks[i].parentLabel);
            if (sc < bestScore) {
                bestScore = sc;
                bestDir = paks[i].parentDir;
            }
        }
        for (const auto& p : paks) {
            if (p.parentDir == bestDir) selected.push_back(p);
        }
    } else {
        selected = std::move(paks);
    }

    if (selected.empty()) return false;

    std::string stageDir = extractDir + "/.nxmm_stage_pak";
    fs::removeDirAll(stageDir);
    std::string destModsDir = stageDir + "/" + ueRel;
    if (!fs::ensureDir(destModsDir)) {
        fs::removeDirAll(stageDir);
        return false;
    }

    std::string modSuffix = textClean::sanitizeFat32Name(modDirName, 36, false, false);
    for (char& c : modSuffix) {
        if (c == ' ') c = '_';
    }
    if (modSuffix.empty()) modSuffix = "mod";

    int movedCount = 0;
    for (const auto& p : selected) {
        std::string lowName = toLowerCopy(p.fileName);
        std::string srcStem = p.fileName.substr(0, p.fileName.size() - 4);
        std::string dstStem = srcStem;

        // Disambiguate generic pakchunk0-Switch.pak so multiple UE4 Switch mods can coexist in ~mods/
        if (lowName == "pakchunk0-switch.pak" || lowName == "pakchunk0-switch_p.pak" || lowName == "mod.pak") {
            dstStem = "pakchunk0-Switch_" + modSuffix;
            if (movedCount > 0) dstStem += "_" + std::to_string(movedCount);
        }

        std::string srcPak = p.parentDir + "/" + p.fileName;
        std::string dstPak = destModsDir + "/" + dstStem + ".pak";
        if (fs::moveFile(srcPak, dstPak)) {
            movedCount++;
            // Also move matching Unreal companion files (.ucas, .utoc, .sig) if present
            static const char* kCompanions[] = {".ucas", ".utoc", ".sig"};
            for (const char* ext : kCompanions) {
                std::string compSrc = p.parentDir + "/" + srcStem + ext;
                if (fs::fileExists(compSrc)) {
                    fs::moveFile(compSrc, destModsDir + "/" + dstStem + ext);
                }
            }
        }
    }

    if (movedCount == 0) {
        fs::removeDirAll(stageDir);
        return false;
    }

    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_pak");
    bool ok = fs::moveDir(stageDir + "/romfs", extractDir + "/romfs");
    fs::removeDirAll(stageDir);
    return ok && inspectDirInstallability(extractDir, upperTid).hasInstallable;
}

/** @brief Wrap bare Nintendo Switch RomFS asset folders (e.g. MK8D Driver/Kart/Audio without romfs/) */
bool tryWrapBareSwitchRomfs(const std::string& extractDir, const std::string& gameTid) {
    // Unwrap up to 2 levels of single-directory wrappers (ignoring helper files like readme.txt)
    std::string candidateRoot = extractDir;
    for (int depth = 0; depth < 2; ++depth) {
        auto items = fs::listItems(candidateRoot);
        std::vector<std::string> dirs;
        for (const auto& e : items) {
            if (!e.isFile && !e.name.empty() && e.name[0] != '.' && !isIgnoredHelperDirName(e.name)) {
                dirs.push_back(e.name);
            }
        }
        if (dirs.size() == 1 && !isKnownSwitchRomfsDir(dirs[0])) {
            candidateRoot = candidateRoot + "/" + dirs[0];
        } else {
            break;
        }
    }

    auto entries = fs::listItems(candidateRoot);
    std::vector<std::string> romfsDirsToWrap;
    for (const auto& e : entries) {
        if (e.isFile || e.name.empty() || e.name[0] == '.') continue;
        if (isIgnoredHelperDirName(e.name)) continue;
        if (!isKnownSwitchRomfsDir(e.name)) continue;

        std::string fullSub = candidateRoot + "/" + e.name;
        // Require real Nintendo Switch asset files inside (skips MK8D loose PNG-only "UI/" folders!)
        if (dirHasSwitchAssets(fullSub)) {
            romfsDirsToWrap.push_back(e.name);
        }
    }

    if (romfsDirsToWrap.empty()) return false;

    std::string stageDir = extractDir + "/.nxmm_stage_romfs";
    fs::removeDirAll(stageDir);
    if (!fs::ensureDir(stageDir + "/romfs")) return false;

    int movedDirs = 0;
    for (const auto& sub : romfsDirsToWrap) {
        if (fs::moveDir(candidateRoot + "/" + sub, stageDir + "/romfs/" + sub)) {
            movedDirs++;
        }
    }

    if (movedDirs == 0) {
        fs::removeDirAll(stageDir);
        return false;
    }

    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_romfs");
    bool ok = fs::moveDir(stageDir + "/romfs", extractDir + "/romfs");
    fs::removeDirAll(stageDir);
    return ok && inspectDirInstallability(extractDir, gameTid).hasInstallable;
}

/**
 * @brief If an extracted archive contains ONLY .pchtxt files nested inside an exefs/ wrapper
 *        (e.g. "60fps/exefs/1.2.0.pchtxt" from switch-ptchtxt-mods) with no binary exefs/romfs
 *        files, flatten the .pchtxt file(s) to extractDir root so ModInstaller converts them to
 *        /atmosphere/exefs_patches/ without creating an empty /atmosphere/contents/<TID>/exefs dir.
 */
void flattenPurePchtxtDir(const std::string& extractDir, const std::string& gameTid) {
    auto scan = inspectDirInstallability(extractDir, gameTid);
    if (!scan.hasInstallable || scan.allRelFiles.empty()) return;

    std::vector<std::string> pchtxtRelPaths;
    bool hasOtherInstallable = false;
    bool hasNestedPchtxt = false;
    for (const auto& rel : scan.allRelFiles) {
        if (endsWithIgnoreCase(rel, ".pchtxt")) {
            pchtxtRelPaths.push_back(rel);
            if (rel.find('/') != std::string::npos) hasNestedPchtxt = true;
        } else if (!ModInstaller::targets::buildTargetPath(rel, gameTid).empty()) {
            hasOtherInstallable = true;
        }
    }

    if (pchtxtRelPaths.empty() || hasOtherInstallable || !hasNestedPchtxt) return;

    std::string stageDir = extractDir + "/.nxmm_stage_pch";
    fs::removeDirAll(stageDir);
    if (!fs::ensureDir(stageDir)) return;

    int moved = 0;
    for (const auto& rel : pchtxtRelPaths) {
        auto slash = rel.rfind('/');
        std::string baseName = (slash == std::string::npos) ? rel : rel.substr(slash + 1);
        std::string dstName = baseName;
        if (moved > 0 && fs::fileExists(stageDir + "/" + dstName)) {
            dstName = std::to_string(moved) + "_" + baseName;
        }
        if (fs::moveFile(extractDir + "/" + rel, stageDir + "/" + dstName)) {
            moved++;
        }
    }

    if (moved == 0) {
        fs::removeDirAll(stageDir);
        return;
    }

    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_pch");
    auto stagedFiles = fs::listItems(stageDir);
    for (const auto& e : stagedFiles) {
        if (e.isFile) fs::moveFile(stageDir + "/" + e.name, extractDir + "/" + e.name);
    }
    fs::removeDirAll(stageDir);
}

/**
 * @brief Archives shipping "<Folder>/<BUILD_ID>.ips" without the exefs_patches/<set>/ path Atmosphere needs.
 *        Several builds of one patch fit in one set; two patches for the same build are alternatives, so leave those alone.
 */
bool tryWrapLooseIps(const std::string& extractDir, const std::string& modDirName) {
    std::vector<std::string> found;
    std::unordered_set<std::string> names;
    std::vector<std::pair<std::string, int>> stack = {{extractDir, 0}};
    while (!stack.empty()) {
        auto [dir, depth] = std::move(stack.back());
        stack.pop_back();
        for (const auto& e : fs::listItems(dir)) {
            if (e.name.empty() || e.name[0] == '.') continue;
            if (!e.isFile) {
                if (depth < 4) stack.push_back({dir + "/" + e.name, depth + 1});
                continue;
            }
            if (!endsWithIgnoreCase(e.name, ".ips")) continue;
            std::string stem = e.name.substr(0, e.name.size() - 4);
            bool isBuildId = stem.size() >= 32 && stem.size() <= 64 &&
                std::all_of(stem.begin(), stem.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
            if (!isBuildId) continue;
            if (!names.insert(toLowerCopy(stem)).second) return false;
            found.push_back(dir + "/" + e.name);
        }
    }
    if (found.empty()) return false;

    std::string stageDir = extractDir + "/.nxmm_stage_ips";
    fs::removeDirAll(stageDir);
    std::string setName = textClean::sanitizeFat32Name(modDirName, 64, false, false);
    std::string setDir = stageDir + "/" + (setName.empty() ? std::string("patch") : setName);
    if (!fs::ensureDir(setDir)) return false;
    bool ok = true;
    for (const auto& path : found) ok = fs::moveFile(path, setDir + path.substr(path.rfind('/'))) && ok;
    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_ips");
    return fs::moveDir(stageDir, extractDir + "/exefs_patches") && ok;
}

ExtractResult extractOpenArchive(
    struct archive* arc,
    int64_t totalArchiveBytes,
    const std::string& destDir,
    ExtractProgressCallback progress,
    std::stop_token token) {

    ExtractResult result;

    fs::removeDirAll(destDir);
    if (!fs::ensureDir(destDir)) {
        result.error = brls::getStr("other/installer/zipExtractFailed");
        return result;
    }

    std::vector<uint8_t> chunkBuf(EXTRACT_CHUNK_BYTES);
    std::unordered_set<std::string> createdDirs;
    createdDirs.insert(destDir);
    auto ensureDirCached = [&](const std::string& dir) -> bool {
        if (createdDirs.count(dir) > 0) return true;
        if (!fs::ensureDir(dir)) return false;
        createdDirs.insert(dir);
        return true;
    };
    struct archive_entry* entry = nullptr;
    int retries = 0;

    while (true) {
        if (token.stop_requested()) {
            result.cancelled = true;
            fs::removeDirAll(destDir);
            return result;
        }

        int rc = archive_read_next_header(arc, &entry);
        if (rc == ARCHIVE_EOF) break;
        if (rc == ARCHIVE_RETRY && ++retries <= 3) continue;
        if (rc < ARCHIVE_WARN || rc == ARCHIVE_RETRY) {
            const char* errStr = archive_error_string(arc);
            result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipExtractFailed");
            fs::removeDirAll(destDir);
            return result;
        }
        retries = 0;

        // Prefer the UTF-8 name: the plain pathname is converted to the (C) locale and can mangle accents
        const char* rawPath = archive_entry_pathname_utf8(entry);
        if (!rawPath || !*rawPath) rawPath = archive_entry_pathname(entry);
        if (!rawPath || !*rawPath) {
            archive_read_data_skip(arc);
            continue;
        }

        if (archive_entry_is_data_encrypted(entry) || archive_entry_is_metadata_encrypted(entry)) {
            // Password-protected archives cannot be extracted on the console; report it clearly
            result.error = brls::getStr("other/installer/archiveEncrypted");
            fs::removeDirAll(destDir);
            return result;
        }

        if (archive_entry_symlink(entry) != nullptr || archive_entry_hardlink(entry) != nullptr) {
            // Skip symlinks and hardlinks for security
            archive_read_data_skip(arc);
            continue;
        }

        mode_t entryType = archive_entry_filetype(entry);
        if (entryType != 0 && entryType != AE_IFREG && entryType != AE_IFDIR) {
            // Skip FIFOs, sockets, and device nodes
            archive_read_data_skip(arc);
            continue;
        }

        size_t rawLen = std::strlen(rawPath);
        bool isDir = (entryType == AE_IFDIR) || (rawLen > 0 && (rawPath[rawLen - 1] == '/' || rawPath[rawLen - 1] == '\\'));

        std::string safeRel;
        if (!textClean::sanitizeArchiveRelPath(rawPath, safeRel)) {
            archive_read_data_skip(arc);
            continue;
        }

        std::string fullPath = destDir + "/" + safeRel;
        if (fullPath.size() >= static_cast<size_t>(FsPath::MAX_LEN - 4)) {
            archive_read_data_skip(arc);
            continue;
        }

        if (isDir) {
            ensureDirCached(fullPath);
            continue;
        }

        auto slashPos = fullPath.rfind('/');
        if (slashPos != std::string::npos && slashPos > 0) {
            if (!ensureDirCached(fullPath.substr(0, slashPos))) {
                result.error = brls::getStr("other/installer/zipExtractFailed");
                fs::removeDirAll(destDir);
                return result;
            }
        }

        {
            FileCloseGuard outFile(std::fopen(fullPath.c_str(), "wb"));
            if (!outFile.fp) {
                result.error = brls::getStr("other/installer/zipExtractFailed");
                fs::removeDirAll(destDir);
                return result;
            }
            std::setvbuf(outFile.fp, nullptr, _IOFBF, EXTRACT_CHUNK_BYTES);

            while (true) {
                if (token.stop_requested()) {
                    result.cancelled = true;
                    break;
                }

                la_ssize_t nread = archive_read_data(arc, chunkBuf.data(), chunkBuf.size());
                if (nread == 0) break;
                if (nread < 0) {
                    const char* errStr = archive_error_string(arc);
                    result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipExtractFailed");
                    break;
                }

                if (std::fwrite(chunkBuf.data(), 1, static_cast<size_t>(nread), outFile.fp) != static_cast<size_t>(nread)) {
                    result.error = brls::getStr("other/api/saveFailed");
                    break;
                }
            }
            // Buffered bytes only reach the card here; a full SD must not leave a silently truncated file
            if (!result.cancelled && result.error.empty() && std::fflush(outFile.fp) != 0) {
                result.error = brls::getStr("other/api/saveFailed");
            }
        }

        if (result.cancelled || !result.error.empty()) {
            fs::removeDirAll(destDir);
            return result;
        }

        result.extractedFiles++;

        if (progress) {
            la_int64_t consumed = archive_filter_bytes(arc, -1);
            float pct = totalArchiveBytes > 0
                ? std::min(99.0f, static_cast<float>(consumed) * 100.0f / static_cast<float>(totalArchiveBytes))
                : 0.0f;
            auto slash = safeRel.rfind('/');
            std::string displayName = (slash == std::string::npos) ? safeRel : safeRel.substr(slash + 1);
            progress(pct, result.extractedFiles, displayName);
        }
    }

    if (result.extractedFiles == 0) {
        fs::removeDirAll(destDir);
        result.error = brls::getStr("other/installer/invalidModStructure");
        return result;
    }

    if (progress) progress(100.0f, result.extractedFiles, "");
    result.success = true;
    return result;
}

} // namespace

ExtractResult extractToDir(
    const std::string& archivePath,
    const std::string& destDir,
    ExtractProgressCallback progress,
    std::stop_token token) {

    ExtractResult result;

    int64_t totalArchiveBytes = fs::getFileSize(archivePath);
    if (totalArchiveBytes <= 0) {
        result.error = brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    ArchiveReadGuard guard;
    if (!guard.ptr) {
        result.error = brls::getStr("other/installer/memAllocFailed");
        return result;
    }

    archive_read_support_filter_all(guard.ptr);
    archive_read_support_format_all(guard.ptr);

    if (archive_read_open_filename(guard.ptr, archivePath.c_str(), EXTRACT_CHUNK_BYTES) != ARCHIVE_OK) {
        const char* errStr = archive_error_string(guard.ptr);
        result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    return extractOpenArchive(guard.ptr, totalArchiveBytes, destDir, std::move(progress), token);
}

ExtractResult extractMultiVolumeToDir(
    const std::vector<std::string>& archivePaths,
    const std::string& destDir,
    ExtractProgressCallback progress,
    std::stop_token token) {

    ExtractResult result;
    if (archivePaths.empty()) {
        result.error = brls::getStr("other/installer/zipOpenFailed");
        return result;
    }
    if (archivePaths.size() == 1) {
        return extractToDir(archivePaths[0], destDir, std::move(progress), token);
    }

    int64_t totalArchiveBytes = 0;
    std::vector<const char*> cPaths;
    cPaths.reserve(archivePaths.size() + 1);
    for (const auto& p : archivePaths) {
        int64_t sz = fs::getFileSize(p);
        if (sz <= 0) {
            result.error = brls::getStr("other/installer/zipOpenFailed");
            return result;
        }
        totalArchiveBytes += sz;
        cPaths.push_back(p.c_str());
    }
    cPaths.push_back(nullptr);

    ArchiveReadGuard guard;
    if (!guard.ptr) {
        result.error = brls::getStr("other/installer/memAllocFailed");
        return result;
    }

    archive_read_support_filter_all(guard.ptr);
    archive_read_support_format_all(guard.ptr);

    if (archive_read_open_filenames(guard.ptr, cPaths.data(), EXTRACT_CHUNK_BYTES) != ARCHIVE_OK) {
        const char* errStr = archive_error_string(guard.ptr);
        result.error = (errStr && *errStr) ? std::string(errStr) : brls::getStr("other/installer/zipOpenFailed");
        return result;
    }

    return extractOpenArchive(guard.ptr, totalArchiveBytes, destDir, std::move(progress), token);
}

bool isZipReadyForDirectInstall(const std::string& zipPath, const std::string& gameTid) {
    ZipReader zip(zipPath);
    if (!zip.isOpen() || zip.files().empty()) return false;

    // Password-protected entries cannot be read by miniz: route through libarchive for a clear error
    if (zip.hasEncryptedEntries()) return false;

    bool hasInstallable = false;
    std::unordered_set<std::string> seenTargets;
    std::unordered_set<std::string> pchtxtParents;

    for (const auto& entry : zip.files()) {
        if (endsWithIgnoreCase(entry.path, ".pchtxt")) {
            // pchtxt spread over several folders may be alternative variants (30fps/ vs 60fps/):
            // extract so variant detection can compare their build ids
            auto slash = entry.path.rfind('/');
            pchtxtParents.insert(toLowerCopy(slash == std::string::npos ? std::string() : entry.path.substr(0, slash)));
            if (pchtxtParents.size() > 1) return false;
            hasInstallable = true;
            continue;
        }
        std::string target = ModInstaller::targets::buildTargetPath(entry.path, gameTid);
        if (!target.empty()) {
            // Multi-variant ZIPs with colliding target paths need extraction & variant normalization
            if (!seenTargets.insert(toLowerCopy(target)).second) return false;
            hasInstallable = true;
        }
    }
    return hasInstallable;
}

int expandNestedArchives(const std::string& extractDir, std::stop_token token) {
    int expanded = 0;
    for (int round = 0; round < 2; ++round) {
        if (token.stop_requested()) break;
        if (inspectDirInstallability(extractDir, "0000000000000000").hasInstallable) break;

        // Collect archives up to 3 levels deep (mods often ship "Mod.zip" > "1.6.zip" + "1.9.zip")
        struct Nested {
            std::string dir;
            std::string name;
        };
        std::vector<Nested> found;
        std::vector<std::pair<std::string, int>> stack;
        stack.push_back({extractDir, 0});
        while (!stack.empty()) {
            auto [cur, depth] = std::move(stack.back());
            stack.pop_back();
            auto items = fs::listItems(cur);
            for (const auto& e : items) {
                if (e.name.empty() || e.name[0] == '.') continue;
                if (!e.isFile) {
                    if (depth < 3) stack.push_back({cur + "/" + e.name, depth + 1});
                    continue;
                }
                if (isNestedArchiveName(e.name) && !isSecondaryRarVolume(e.name)) found.push_back({cur, e.name});
            }
        }
        if (found.empty()) break;

        int roundExpanded = 0;
        for (const auto& n : found) {
            if (token.stop_requested()) break;
            std::string archivePath = n.dir + "/" + n.name;
            std::string stem = n.name.substr(0, n.name.rfind('.'));
            if (endsWithIgnoreCase(stem, ".part1") || endsWithIgnoreCase(stem, ".part01") || endsWithIgnoreCase(stem, ".part001")) {
                stem = stem.substr(0, stem.rfind('.'));
            }
            std::string dest = fs::ensureUniqueDirPath(n.dir + "/" + (stem.empty() ? std::string("archive") : stem));

            // Gather every volume of a multi-part RAR that lives next to this first volume
            std::vector<std::string> volumes;
            std::string lowName = toLowerCopy(n.name);
            if (lowName.find(".part") != std::string::npos && endsWithIgnoreCase(lowName, ".rar")) {
                std::string volStem = rarVolumeStem(n.name);
                auto siblings = fs::listItems(n.dir);
                for (const auto& s : siblings) {
                    if (s.isFile && endsWithIgnoreCase(s.name, ".rar") && rarVolumeStem(s.name) == volStem) {
                        volumes.push_back(n.dir + "/" + s.name);
                    }
                }
                std::sort(volumes.begin(), volumes.end());
            }

            ExtractResult r = volumes.size() > 1
                ? extractMultiVolumeToDir(volumes, dest, {}, token)
                : extractToDir(archivePath, dest, {}, token);
            if (!r.success) continue;
            if (volumes.size() > 1) {
                for (const auto& v : volumes) fs::deleteFile(v);
            } else {
                fs::deleteFile(archivePath);
            }
            ++roundExpanded;
        }
        expanded += roundExpanded;
        if (roundExpanded == 0) break;
    }
    return expanded;
}

bool findVariantChoice(const std::string& extractDir, const std::string& gameTid,
                       const std::string& gameVersionHint, VariantChoice& out) {
    return findVariantChoiceImpl(extractDir, toUpperCopy(gameTid), gameVersionHint, out);
}

bool applyVariantChoice(const std::string& extractDir, const std::string& gameTid,
                        const VariantChoice& choice, size_t index) {
    return applyVariantChoiceImpl(extractDir, toUpperCopy(gameTid), choice, index);
}

bool normalizeExtractedModDir(
    const std::string& extractDir,
    const std::string& gameTid,
    const std::string& modDirName,
    const std::string& gameVersionHint) {

    std::string upperTid = toUpperCopy(gameTid);

    // 0. Check if directory is already directly installable (and resolve multi-variant collisions if any)
    auto initialScan = inspectDirInstallability(extractDir, upperTid);
    if (!initialScan.hasInstallable && !initialScan.hasPcOnly && expandNestedArchives(extractDir) > 0) {
        initialScan = inspectDirInstallability(extractDir, upperTid);
    }
    if (initialScan.hasInstallable) {
        // pchtxt collisions (same build id in two variants) are not visible in hasTargetCollision,
        // so always run the variant resolver; it is a no-op when nothing collides.
        resolveMultiVariantCollisions(extractDir, upperTid, gameVersionHint);
        flattenPurePchtxtDir(extractDir, upperTid);
        return true;
    }

    // Never auto-wrap archives containing PC-only executables/loaders
    if (initialScan.hasPcOnly) return false;

    // 1. Super Smash Bros. Ultimate ARCropolis auto-wrapping
    if (upperTid == SMASH_ULTIMATE_TID) {
        std::string candidateRoot = extractDir;
        std::string folderName = modDirName;

        auto topEntries = fs::listItems(extractDir);
        std::vector<fs::DirEntry> nonDotTop;
        for (const auto& e : topEntries) {
            if (!e.name.empty() && e.name[0] != '.') nonDotTop.push_back(e);
        }
        if (nonDotTop.size() == 1 && !nonDotTop[0].isFile) {
            candidateRoot = extractDir + "/" + nonDotTop[0].name;
            if (!nonDotTop[0].name.empty()) folderName = nonDotTop[0].name;
        }

        auto entries = fs::listItems(candidateRoot);
        bool looksLikeArcropolis = false;
        for (const auto& entry : entries) {
            if (isArcropolisMarker(entry.name)) {
                looksLikeArcropolis = true;
                break;
            }
        }
        if (looksLikeArcropolis) {
            std::string cleanFolder = textClean::sanitizeFat32Name(folderName, 64, false, false);
            if (cleanFolder.empty()) cleanFolder = "arcropolis_mod";

            std::string stageDir = extractDir + "/.nxmm_stage_arc";
            fs::removeDirAll(stageDir);
            std::string modsBase = stageDir + "/ultimate/mods";
            if (fs::ensureDir(modsBase)) {
                bool movedOk = false;
                if (candidateRoot != extractDir) {
                    movedOk = fs::moveDir(candidateRoot, modsBase + "/" + cleanFolder);
                } else {
                    if (fs::ensureDir(modsBase + "/" + cleanFolder)) {
                        movedOk = true;
                        for (const auto& e : entries) {
                            if (e.name.empty() || e.name[0] == '.') continue;
                            std::string src = extractDir + "/" + e.name;
                            std::string dst = modsBase + "/" + cleanFolder + "/" + e.name;
                            if (e.isFile) fs::moveFile(src, dst);
                            else fs::moveDir(src, dst);
                        }
                    }
                }
                if (movedOk) {
                    cleanupNonDotEntriesExcept(extractDir, ".nxmm_stage_arc");
                    bool finalOk = fs::moveDir(stageDir + "/ultimate", extractDir + "/ultimate");
                    fs::removeDirAll(stageDir);
                    if (finalOk) return true;
                } else {
                    fs::removeDirAll(stageDir);
                }
            }
        }
    }

    // 2. Unreal Engine Switch <Proj>/Content/Paks/... missing romfs/ prefix (e.g. DBFZ RED/Content/Paks/~mods/)
    if (tryWrapUnrealContentPaks(extractDir, upperTid)) return true;

    // 2b. Bare <BUILD_ID>.ips files without the exefs_patches/ wrapper
    if (tryWrapLooseIps(extractDir, modDirName)) return true;

    // 3. Known Unreal Engine Switch games shipping bare .pak files (e.g. DBFZ Hyperbolic Time Chamber (Switch))
    if (tryWrapBareUnrealPak(extractDir, upperTid, modDirName)) return true;

    // 4. Bare Nintendo Switch RomFS asset folders without romfs/ prefix (e.g. MK8D Driver/Kart/Audio, Zelda Actor/Pack)
    if (tryWrapBareSwitchRomfs(extractDir, upperTid)) return true;

    return false;
}

} // namespace archiveExtractor
