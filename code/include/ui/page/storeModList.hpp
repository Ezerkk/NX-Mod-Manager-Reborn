/**
 * StoreModList - Online store mod/cheat list page (IModStoreProvider-backed)
 */

#pragma once

#include "core/gameManager.hpp"
#include "core/modManager.hpp"
#include "core/storeModManager.hpp"
#include "ui/core/page.hpp"
#include "ui/core/shellState.hpp"
#include "ui/view/contextMenu.hpp"
#include "ui/view/recyclingGrid.hpp"
#include "utils/threadPool.hpp"
#include <borealis.hpp>
#include <optional>
#include <stop_token>
#include <string>

class StoreModList : public Page, public ShellState {
public:
    StoreModList(
        std::string gameTid,
        std::string gameName,
        std::string gameIconKey,
        GameManager& gameManager,
        ModManager* localModManager = nullptr,
        std::string gameVersion = "...",
        bool fromModList = false);
    ~StoreModList() override;

    BRLS_BIND(RecyclingGrid, m_grid, "storeModList/grid");
    BRLS_BIND(brls::Label, m_emptyHint, "storeModList/emptyHint");

    void onContentAvailable() override;

private:
    std::stop_source m_queryStopSource;
    std::stop_source m_pageStopSource;
    StoreModManager m_manager;
    std::string m_gameName;
    std::string m_gameIconKey;
    int m_focusedIndex = 0;
    bool m_loading = false;
    bool m_cardLoading = false;

    // Filter menu & submenus
    bool m_categoriesLoaded = false;
    bool m_filterDirty = false;
    ContextMenuPage m_filterMenu{brls::getStr("page/storeModList/filterMenuTitle")};
    ContextMenuPage m_sourceMenu{brls::getStr("page/storeGameList/sourceTitle")};
    ContextMenuPage m_sortMenu{brls::getStr("page/storeModList/sortMenuTitle")};
    ContextMenuPage m_categoryMenu{brls::getStr("page/storeModList/typeMenuTitle")};
    ContextMenuSubmenuEntry* m_categoryEntry = nullptr;

    GameManager& m_gameManager;
    ModManager* m_localModManager = nullptr;
    std::optional<ModManager> m_pageModManager;
    std::string m_gameVersion;
    bool m_fromModList = false;
    bool m_localManagerReady = false;
    std::optional<api::mod::ModListResult> m_pendingFirstPage;
    WaitableTask m_localManagerTask;

    TitleState getHeaderTitle() const;
    void setHeader();
    void setHeaderTitle();
    void setupNavigationActions();
    void setupGrid();
    void setQueryActionsAvailable(bool available);
    bool handleBackOrResetSearch();
    void switchSource();
    void loadNextPage();
    void onPageLoaded(api::mod::ModListResult result, std::stop_token token);
    void setupSearch();
    void setupFilterMenu();
    void loadCategoryMenu();
    void reloadData();
    void showSkeletons();
    void tryFinishInitialLoad();
    void startCardLoader();
    void submitNextCard();
    void showCard(size_t index);
    void startLocalModManagerTask();
    void prepareLocalModManager();
    void onLocalModManagerReady();
    bool isFromModList() const;
    void applyLocalState(api::mod::ModList& mod);
    void openDetail(size_t index);
};
