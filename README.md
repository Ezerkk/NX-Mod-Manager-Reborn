<div align="center">
  <img src="./.github/forReadme/icon.png" width="200"><br>

  <h1>NX Mod Manager Reborn</h1>

  <p><strong>Fork comunitário mantido por <a href="https://github.com/Ezerkk">Ezerkk</a></strong><br>
  Baseado no <a href="https://github.com/TOM-BadEN/NX-Mod-Manager">NX-Mod-Manager</a> de <strong>TOM-BadEN</strong></p>

  <p><a href="./README.md">Português (BR)</a>&nbsp;&nbsp;&nbsp;&nbsp;<a href="./README_EN.md">English</a></p>
</div>

---

## Sobre o Fork

O **NX Mod Manager Reborn** é um fork mantido por **Ezerkk** focado em restaurar os downloads online de mods e cheats no Nintendo Switch **sem depender de servidor próprio**, preservando a interface moderna e o poderoso gerenciador local do `NX-Mod-Manager` original (LayeredFS, detecção de conflitos CRC32, conversão automática de `pchtxt` para IPS, MTP e FTP) e garantindo compilação atualizada para firmwares recentes (**HOS 21.x / 22.x / 23.5.0+** e **Atmosphère 1.12.2+**).

### O que mudou neste fork

- **Loja de Mods via GameBanana (`GameBananaProvider`)**:
  - Consulta direta à API pública v11 do GameBanana — custo zero de hospedagem.
  - Filtro **"Apenas compatíveis com Switch"** com verificação em lote da árvore interna dos arquivos.
  - Resolução de Title ID (TID) → GameBanana ID via `data/tid_map.json` remoto (com cache local no SD) e fallback automático pelo título em inglês via `libnx` (`ns`).
  - Categorias, ordenação, busca, paginação, descrição, prévias de imagens com proteção de RAM (inclusive em Applet Mode) e inspeção prévia da árvore de arquivos (`romfs`, `exefs`, `exefs_patches`, `cheats`, ARCropolis).
- **Mods Gráficos & Patches de Switch via GitHub (`GitHubSwitchModsProvider`)**:
  - **Gráficos Switch (`cucholix/NX-IPS-romfs-compilation`, MIT)**: mais de 220 jogos de Nintendo Switch com mods gráficos IPS/RomFS (resolução, sombras, draw distance, filtragem anisotrópica) criados pela comunidade (`cucholix`, `ECLIPSE00074`, `MasaGratoR`, `theboy181`, `Fl4sh_`, `StevensND`, `Hazerou`, `KeatonTheBot`), incluindo suporte a arquivos `.rar` multi-parte e `.pchtxt`.
  - **Patches Switch (`theboy181/switch-ptchtxt-mods`)**: patches `.pchtxt` de 60/120 FPS, resolução, ultrawide e ajustes visuais por versão do jogo, convertidos automaticamente para IPS32 ao instalar.
  - **60 FPS e Resolução (`Kenji-NX/switch-pchtxt-mods`)**: patches `.pchtxt` de FPS, resolução e visuais de `KeatonTheBot` para mais de 60 jogos.
  - **60 FPS (`StevensND/switch-port-mods` e `StevensND/ue4-emuswitch-60fps`)**: patches de 60 FPS, resolução e visuais para mais de 80 jogos, incluindo Unreal Engine. O autor testa em emuladores; os arquivos feitos para o Switch real aparecem com `[Switch]`.
- **Loja de Cheats via GitHub (`GitHubCheatsProvider` · `CostelaCNX/switch-cheats-db`)**:
  - Seletor direto na aba de Loja (`Y` ou menu `X`) para alternar entre **Mods (GameBanana)**, **Gráficos Switch (cucholix)**, **Patches Switch (theboy181)**, **Kenji-NX**, **StevensND** e **Cheats (CostelaCNX)**.
  - Consulta diretamente a base pública [`CostelaCNX/switch-cheats-db`](https://github.com/CostelaCNX/switch-cheats-db) (mantida por **CostelaBR**, atualizada diariamente via GitHub Actions), com suporte completo a **Gameplay Cheats (`cheats/`)**, **60FPS / Gráficos (`cheats_gfx/`)** e **GBAtemp Cheats (`cheats_gbatemp/`)**, expiração automática de cache em memória e atualização imediata pelo botão **Atualizar Fontes**.
- **Extração universal de arquivos (`libarchive`)**:
  - Download em streaming direto para o cartão SD (sem carregar arquivos grandes na RAM) com suporte a cancelamento e sanitização de nomes FAT32.
  - Suporte a `.zip`, `.rar` e `.7z`, conectando automaticamente ao detector inteligente de estrutura, verificador de conflitos CRC32 e conversor `pchtxt` → IPS do `NX-Mod-Manager`.
- **Atualizações via GitHub Releases**:
  - Verificação de novas versões e histórico direto de `Ezerkk/NX-Mod-Manager-Reborn`.
- **Compatibilidade com Firmwares Atuais (HOS 21.x–23.5.0+ / Atmosphère 1.12.2+)**:
  - Compilado com `devkitA64` (GCC 16 / newlib recente) e `libnx` atual, com descomprimidor de NACP do HOS 21.0.0+ e encerramento limpo de sockets, threads e serviços na saída.

## Créditos e Autoria

Este fork só existe graças ao trabalho incrível da comunidade open-source de Nintendo Switch:

| Papel | Autor | Projeto / Contribuição |
| --- | --- | --- |
| **Mantenedor do Fork** | [**Ezerkk**](https://github.com/Ezerkk) | [NX-Mod-Manager-Reborn](https://github.com/Ezerkk/NX-Mod-Manager-Reborn) — Integração GameBanana/GitHub, `libarchive`, `IModStoreProvider`, suporte HOS 23.5.0+ |
| **Projeto Base** | [**TOM-BadEN**](https://github.com/TOM-BadEN) | [NX-Mod-Manager](https://github.com/TOM-BadEN/NX-Mod-Manager) — Interface Borealis/deko3d, gerenciador LayeredFS local, CRC32, conversor `pchtxt`→IPS, MTP/FTP |
| **Referência GameBanana** | [**PoloNX**](https://github.com/PoloNX) | [SimpleModDownloader](https://github.com/PoloNX/SimpleModDownloader) — Referência de endpoints da API pública do GameBanana, validação de estrutura e fluxo de extração |
| **Inspiração de Estrutura** | [**nadrino**](https://github.com/nadrino) | [SimpleModManager](https://github.com/nadrino/SimpleModManager) — Referência de organização de diretórios de mods no Switch |
| **Fonte de Cheats Switch** | [**CostelaBR / CostelaCNX**](https://github.com/CostelaCNX) | [switch-cheats-db](https://github.com/CostelaCNX/switch-cheats-db) — Base pública de cheats para Nintendo Switch atualizada diariamente (`cheats/`, `cheats_gfx/`, `cheats_gbatemp/`), também creditando **HamletDuFromage**, **CheatSlips**, **ChanseyIsTheBest**, **GBAtemp** e autores da comunidade |
| **Fonte Gráficos Switch (MIT)** | [**cucholix**](https://github.com/cucholix) & comunidade | [NX-IPS-romfs-compilation](https://github.com/cucholix/NX-IPS-romfs-compilation) — Compilação de mods gráficos IPS/RomFS para Switch (créditos a **ECLIPSE00074**, **MasaGratoR**, **theboy181**, **Fl4sh_**, **StevensND**, **Hazerou**, **KeatonTheBot** e colaboradores) |
| **Fonte Patches Switch** | [**theboy181**](https://github.com/theboy181) | [switch-ptchtxt-mods](https://github.com/theboy181/switch-ptchtxt-mods) — Patches `.pchtxt` de FPS, resolução e gráficos para Nintendo Switch |
| **Fonte 60 FPS e Resolução** | [**KeatonTheBot**](https://github.com/KeatonTheBot) | [Kenji-NX/switch-pchtxt-mods](https://github.com/Kenji-NX/switch-pchtxt-mods) — Patches `.pchtxt` de FPS, resolução e visuais |
| **Fonte 60 FPS** | [**StevensND**](https://github.com/StevensND) | [switch-port-mods](https://github.com/StevensND/switch-port-mods) e [ue4-emuswitch-60fps](https://github.com/StevensND/ue4-emuswitch-60fps) — Patches de 60 FPS, resolução e visuais |

### Bibliotecas de Terceiros

- [borealis](https://github.com/xfangfang/borealis) (`xfangfang`, `natinusala`)
- [libhaze](https://github.com/Atmosphere-NX/Atmosphere/tree/master/troposphere/haze) & [ftpsrv](https://github.com/ITotalJustice/ftpsrv) (`ITotalJustice`)
- [yyjson](https://github.com/ibireme/yyjson) (`ibireme`)
- [libarchive](https://www.libarchive.org/), [libcurl](https://curl.se/), [mbedTLS](https://github.com/Mbed-TLS/mbedtls), [libwebp](https://developers.google.com/speed/webp)
- [miniz](https://github.com/richgel999/miniz) (`richgel999`)
- [libnxtc](https://github.com/DarkMatterCore/libnxtc) (`DarkMatterCore`)
- [cpp-pinyin](https://github.com/wolfgitpr/cpp-pinyin) (`wolfgitpr`) & [QR-Code-generator](https://github.com/nayuki/QR-Code-generator) (`nayuki`)

## Compilação

### Requisitos (`devkitPro`)

```bash
dkp-pacman -Syu
dkp-pacman -S switch-dev switch-curl switch-mbedtls switch-libarchive switch-libwebp switch-glm
```

### Comandos

```bash
make          # Compila build_switch_D3D/NX-Mod-Manager-Reborn.nro
make clean    # Limpa o diretório de build
```

## Licença

Este projeto é distribuído sob a licença [**GPL-2.0**](LICENSE), mantendo compatibilidade total com o repositório base `TOM-BadEN/NX-Mod-Manager` e com implementação original (*clean-room*) da integração com a API pública do GameBanana.
