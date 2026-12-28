<div align="center">
  <img src="./.github/forReadme/icon.png" width="200"><br>

  <h1>NX Mod Manager Reborn</h1>

  <p><strong>Community fork maintained by <a href="https://github.com/Ezerkk">Ezerkk</a></strong><br>
  Based on <a href="https://github.com/TOM-BadEN/NX-Mod-Manager">NX-Mod-Manager</a> by <strong>TOM-BadEN</strong></p>

  <p><a href="./README.md">Português (BR)</a>&nbsp;&nbsp;&nbsp;&nbsp;<a href="./README_EN.md">English</a></p>
</div>

---

## About

**NX Mod Manager Reborn** is a Nintendo Switch homebrew mod manager fork maintained by **Ezerkk**, based on **TOM-BadEN**'s `NX-Mod-Manager`. Because the original app's private store server is no longer available, this fork replaces the dead store backend with a modular `IModStoreProvider` architecture powered by **GameBanana's public API** and **public GitHub cheat repositories** — requiring zero private server hosting — while preserving all local mod management features and targeting modern Switch firmwares (**HOS 21.x / 22.x / 23.5.0+** and **Atmosphère 1.12.2+**).

## Key Features

- **Online Mod Store (GameBanana)**:
  - Queries GameBanana's public v11 API directly via `libcurl` + `yyjson`, with a persisted **"Switch Compatible Only"** batch archive-tree filter.
  - Resolves Nintendo Switch Title IDs (TID) to GameBanana Game IDs using a cached remote [`data/tid_map.json`](data/tid_map.json) hosted on GitHub, with automatic fallback via `libnx` (`ns`) English title lookup.
  - Supports categories, sorting, search, pagination, descriptions, memory-safe image previews (Applet Mode friendly), and pre-download archive tree inspection (`romfs`, `exefs`, `exefs_patches`, `cheats`, ARCropolis).
- **Switch Graphics & Patches Stores (GitHub)**:
  - **Switch Graphics (`cucholix/NX-IPS-romfs-compilation`, MIT License)**: 220+ Nintendo Switch IPS/RomFS graphics, resolution, shadow, and LOD mods compiled by `cucholix` with full credit to `ECLIPSE00074`, `MasaGratoR`, `theboy181`, `Fl4sh_`, `StevensND`, `Hazerou`, `KeatonTheBot` & contributors, including multi-volume `.rar` and `.pchtxt` support.
  - **Switch Patches (`theboy181/switch-ptchtxt-mods`)**: per-game-version `.pchtxt` patches (60/120 FPS, resolution, ultrawide, visual tweaks) automatically converted to IPS32 on install.
  - **60 FPS & Resolution (`Kenji-NX/switch-pchtxt-mods`)**: FPS, resolution and visual `.pchtxt` patches by `KeatonTheBot` for 60+ games.
  - **60 FPS (`StevensND/switch-port-mods` and `StevensND/ue4-emuswitch-60fps`)**: 60 FPS, resolution and visual patches for 80+ games, including Unreal Engine titles. The author tests on emulators; files made for real hardware are tagged `[Switch]`.
- **Online Cheats Store (GitHub · `CostelaCNX/switch-cheats-db`)**:
  - Switch between **Mods (GameBanana)**, **Switch Graphics (cucholix)**, **Switch Patches (theboy181)**, **Kenji-NX**, **StevensND**, and **Cheats (CostelaCNX)** directly inside the Store tab (`Y` or `X` menu).
  - Fetches cheats organized by Title ID and Build ID directly from [`CostelaCNX/switch-cheats-db`](https://github.com/CostelaCNX/switch-cheats-db) (maintained by **CostelaBR**, updated daily via GitHub Actions), supporting **Gameplay Cheats (`cheats/`)**, **60FPS / Graphics (`cheats_gfx/`)**, and **GBAtemp Cheats (`cheats_gbatemp/`)**, with automatic RAM cache expiry and on-demand refresh via **Refresh Sources**.
- **Universal Download & Extraction Pipeline**:
  - Streams downloads directly to the SD card (never buffers entire mods in RAM) with progress reporting, cancellation, and FAT32 filename sanitization.
  - Extracts `.zip`, `.rar`, and `.7z` archives via `libarchive` and feeds them directly into `NX-Mod-Manager`'s smart structure detector, CRC32 conflict checker, and automatic `pchtxt`-to-IPS converter.
- **Full Local Manager Preserved**:
  - LayeredFS installation/uninstallation, reference counting, one-click disable/restore, MTP (USB) & FTP (Wi-Fi) transfer, Monster Hunter Rise & Don't Starve special rules, dark/light themes, multi-language UI.
- **Modern Switch Firmware Compatibility**:
  - Built with modern `devkitA64` (GCC 16 / newlib) & `libnx` targeting HOS 21.0.0–23.5.0+ and Atmosphère 1.12.2+, including HOS 21+ compressed NACP support and clean shutdown of sockets, services, and worker threads.

## Credits & Attribution

| Role | Author | Project / Contribution |
| --- | --- | --- |
| **Fork Maintainer** | [**Ezerkk**](https://github.com/Ezerkk) | [NX-Mod-Manager-Reborn](https://github.com/Ezerkk/NX-Mod-Manager-Reborn) — GameBanana & GitHub Cheats integration, `IModStoreProvider`, `libarchive` pipeline, modern HOS compatibility |
| **Original Base Project** | [**TOM-BadEN**](https://github.com/TOM-BadEN) | [NX-Mod-Manager](https://github.com/TOM-BadEN/NX-Mod-Manager) — Borealis/deko3d UI, local LayeredFS manager, CRC32 conflict detection, `pchtxt`-to-IPS converter, MTP/FTP |
| **GameBanana Reference** | [**PoloNX**](https://github.com/PoloNX) | [SimpleModDownloader](https://github.com/PoloNX/SimpleModDownloader) — Reference for GameBanana public API endpoints, mod structure inspection & extraction flow |
| **Directory Organization Inspiration** | [**nadrino**](https://github.com/nadrino) | [SimpleModManager](https://github.com/nadrino/SimpleModManager) — Mod folder organization inspiration |
| **Switch Cheats Source** | [**CostelaBR / CostelaCNX**](https://github.com/CostelaCNX) | [switch-cheats-db](https://github.com/CostelaCNX/switch-cheats-db) — Daily-updated Nintendo Switch cheats database (`cheats/`, `cheats_gfx/`, `cheats_gbatemp/`), also crediting **HamletDuFromage**, **CheatSlips**, **ChanseyIsTheBest**, **GBAtemp** & community cheat authors |
| **Switch Graphics Source (MIT)** | [**cucholix**](https://github.com/cucholix) & community | [NX-IPS-romfs-compilation](https://github.com/cucholix/NX-IPS-romfs-compilation) — Nintendo Switch IPS/RomFS graphics mods compilation (crediting **ECLIPSE00074**, **MasaGratoR**, **theboy181**, **Fl4sh_**, **StevensND**, **Hazerou**, **KeatonTheBot** & contributors) |
| **Switch Patches Source** | [**theboy181**](https://github.com/theboy181) | [switch-ptchtxt-mods](https://github.com/theboy181/switch-ptchtxt-mods) — Nintendo Switch FPS, resolution & graphics `.pchtxt` patches |
| **60 FPS & Resolution Source** | [**KeatonTheBot**](https://github.com/KeatonTheBot) | [Kenji-NX/switch-pchtxt-mods](https://github.com/Kenji-NX/switch-pchtxt-mods) — FPS, resolution & visual `.pchtxt` patches |
| **60 FPS Source** | [**StevensND**](https://github.com/StevensND) | [switch-port-mods](https://github.com/StevensND/switch-port-mods) and [ue4-emuswitch-60fps](https://github.com/StevensND/ue4-emuswitch-60fps) — 60 FPS, resolution & visual patches |

### Third-Party Open-Source Libraries

- [borealis](https://github.com/xfangfang/borealis) (`xfangfang`, `natinusala`)
- [libhaze](https://github.com/Atmosphere-NX/Atmosphere/tree/master/troposphere/haze) & [ftpsrv](https://github.com/ITotalJustice/ftpsrv) (`ITotalJustice`)
- [yyjson](https://github.com/ibireme/yyjson) (`ibireme`)
- [libarchive](https://www.libarchive.org/), [libcurl](https://curl.se/), [mbedTLS](https://github.com/Mbed-TLS/mbedtls), [libwebp](https://developers.google.com/speed/webp)
- [miniz](https://github.com/richgel999/miniz) (`richgel999`)
- [libnxtc](https://github.com/DarkMatterCore/libnxtc) (`DarkMatterCore`)
- [cpp-pinyin](https://github.com/wolfgitpr/cpp-pinyin) (`wolfgitpr`) & [QR-Code-generator](https://github.com/nayuki/QR-Code-generator) (`nayuki`)

## Building

**Requirements (`devkitPro`):**

```bash
dkp-pacman -Syu
dkp-pacman -S switch-dev switch-curl switch-mbedtls switch-libarchive switch-libwebp switch-glm
```

**Build commands:**

```bash
make          # Build build_switch_D3D/NX-Mod-Manager-Reborn.nro
make clean    # Clean build directory
```

## License

This project is licensed under [**GPL-2.0**](LICENSE), preserving full compatibility with `TOM-BadEN/NX-Mod-Manager`. The GameBanana API integration is an original clean-room implementation against GameBanana's public REST API.
