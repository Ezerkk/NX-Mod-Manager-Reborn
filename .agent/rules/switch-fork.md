# Regras do Projeto — Fork NX-Mod-Manager-Reborn (Ezerkk)

## Identidade, Autoria e Créditos
- Criador e mantenedor deste fork: **Ezerkk** (https://github.com/Ezerkk/NX-Mod-Manager-Reborn).
- Créditos obrigatórios (nunca remover de headers, LICENSE, README ou tela About/Help):
  - **TOM-BadEN**: criador original do `NX-Mod-Manager` (base da UI, gerenciador local, detecção de conflitos, conversor `pchtxt` para IPS, MTP/FTP).
  - **PoloNX**: criador do `SimpleModDownloader` (referência de integração com a API pública do GameBanana, validação de estrutura de mods e extração).
  - **nadrino**: criador do `SimpleModManager` (referência de organização de diretórios de mods).
- **Licença (GPL-2.0):** Este projeto permanece licenciado sob **GPL-2.0** (compatível com o repositório base `TOM-BadEN/NX-Mod-Manager`). Toda a integração com a API pública do GameBanana deve ser implementação original (*clean-room*) usando a pilha do próprio projeto (`libcurl` via `http.hpp` + `yyjson`), sem copiar arquivos-fonte GPL-3.0 de `_ref/SimpleModDownloader`.

## Alvo Técnico (Nintendo Switch — HOS 21.x / 22.x / 23.5.0+ e Atmosphère 1.12.2+)
- Compilar sempre mirando o toolchain atual do `devkitA64` e `libnx` recente.
- Não usar APIs ou macros removidas/depreciadas do `libnx` (respeitar prefixos `NX_` como `NX_PACKED` e `NX_NORETURN`).
- Garantir encerramento limpo de serviços e recursos (`socketExit`, `ns`, `fs`, `FrameQueue`, threads, handles de `libcurl`/`libarchive`) na saída do loop principal e `userAppExit` (crítico para o ciclo de vida de apps/applets no HOS 22.0.0–23.5.0+).
- Atenção extrema ao uso de RAM (especialmente em Applet Mode): limitar downloads simultâneos, fazer streaming direto para disco no cartão SD via `libcurl` e liberar texturas/thumbnails fora da tela.
- Sanitizar nomes de arquivos/pastas vindos da internet para compatibilidade estrita com FAT32 no cartão SD.

## Regras de Código e Arquitetura
- Não utilizar blocos `try` / `catch` em `code/` (seguir o estilo existente sem exceções C++, usando códigos de retorno/estados explícitos).
- Nunca modificar código-fonte dentro dos submódulos de framework (ex.: `library/borealis`); quando necessário, aplicar overrides via CMake como já feito em `CMakeLists.txt`.
- A pasta `_ref/SimpleModDownloader` é SOMENTE LEITURA para consulta de endpoints públicos; nunca copiar arquivos de UI (Borealis) ou código GPL-3.0 dela, nem incluir `_ref/` em commits.
- Após cada etapa relevante, compilar o `.nro` e validar que o build conclui sem erros.
