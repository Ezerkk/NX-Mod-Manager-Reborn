/**
 * StoreModList implementation (IModStoreProvider-backed)
 */

#include "ui/page/storeModList.hpp"
#include "common/config.hpp"
#include "common/modInfo.hpp"
#include "common/settings.hpp"
#include "core/audio.hpp"
#include "core/frameQueue.hpp"
#include "store/storeProviderRegistry.hpp"
#include "ui/core/pageHost.hpp"
#include "ui/dataSource/storeModListDS.hpp"
#include "ui/navigation/navigationGroups.hpp"
#include "ui/page/storeGameList.hpp"
#include "ui/page/storeModDetail.hpp"
#include "ui/view/dialog/customDialog.hpp"
#include "ui/view/dialog/keyboardInput.hpp"
#include "ui/view/storeModCard.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include <borealis/core/i18n.hpp>
#include <climits>
#include <cstdlib>
#include <utility>

namespace {

struct FilterOption {
    std::string value;
    std::string label;
    std::string hint;
};

const std::vector<FilterOption>& sortOptions() {
    static const std::vector<FilterOption> options = {
        {"latest", brls::getStr("page/storeModList/sortLatest"), brls::getStr("page/storeModList/sortLatestDesc")},
        {"download", brls::getStr("page/storeModList/sortDownload"), brls::getStr("page/storeModList/sortDownloadDesc")},
        {"like", brls::getStr("page/storeModList/sortLike"), brls::getStr("page/storeModList/sortLikeDesc")},
    };
    return options;
}

const char* sortLabel(const std::string& sort) {
    for (auto& option : sortOptions()) {
        if (option.value == sort) return option.label.c_str();
    }
    return sortOptions().front().label.c_str();
}

std::string sortIcon(const std::string& sort) {
    if (sort == "download") return format::themedIconPath("img/menu/download");
    if (sort == "like") return format::themedIconPath("img/menu/like");
    return format::themedIconPath("img/menu/time");
}

} // namespace

StoreModList::StoreModList(
    std::string gameTid,
    std::string gameName,
    std::string gameIconKey,
    GameManager& gameManager,
    ModManager* localModManager,
    std::string gameVersion,
    bool fromModList)
    : m_manager(std::move(gameTid))
    , m_gameName(std::move(gameName))
    , m_gameIconKey(std::move(gameIconKey))
    , m_gameManager(gameManager)
    , m_localModManager(localModManager)
    , m_gameVersion(std::move(gameVersion))
    , m_fromModList(fromModList) {
    inflateFromXMLRes("xml/view/page/storeModList.xml");
    m_manager.setSwitchOnly(Settings::getBool("Store", "switchOnly", true));

    auto initProv = StoreProviderRegistry::instance().activeProvider();
    appLog::info("StoreModList", "Opened game " + m_manager.gameTid() +
                 " (source=" + (initProv ? initProv->providerKey() : std::string("none")) +
                 ", switchOnly=" + (m_manager.getSwitchOnly() ? "true" : "false") + ")");

    setHeader();
}

StoreModList::~StoreModList() {
    m_queryStopSource.request_stop();
    m_pageStopSource.request_stop();
}

TitleState StoreModList::getHeaderTitle() const {
    auto provider = StoreProviderRegistry::instance().activeProvider();
    TitleState titleState;
    titleState.iconTextureKey = m_gameIconKey;
    titleState.iconPath = config::defaultGameIconResource;
    titleState.title = m_manager.getKeyword().empty()
        ? m_gameName
        : brls::getStr("page/storeModList/titleSearch", m_manager.getKeyword());

    std::string versionPart = (m_gameVersion != "...")
        ? brls::getStr("page/storeModList/localVersion", format::cleanVersion(m_gameVersion))
        : brls::getStr("page/storeModList/notInstalled");
    std::string sub = provider ? (provider->displayName() + "  ·  " + versionPart) : versionPart;
    if (provider && provider->id() == StoreProviderId::GameBanana && m_manager.getSwitchOnly()) {
        sub += "  ·  " + brls::getStr("page/storeModList/switchOnlyTag");
    }
    titleState.subtitle = std::move(sub);
    return titleState;
}

void StoreModList::setHeader() {
    HeaderState headerState;
    if (isFromModList()) headerState.setNavigation(createModNavigationState(ModNavigationPage::StoreModList));
    headerState.setTitle(getHeaderTitle());
    ShellState::setHeaderState(headerState);
}

void StoreModList::setHeaderTitle() {
    ShellState::setHeaderTitle(getHeaderTitle());
}

void StoreModList::setupNavigationActions() {
    if (!isFromModList()) return;

    registerAction("", brls::BUTTON_LT, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        shakeHeaderNav(false);
        return true;
    }, true);

    registerAction("", brls::BUTTON_RT, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        Page::popPage(PageAnimType::SlideFromRight);
        return true;
    }, true);
}

void StoreModList::onContentAvailable() {
    setupGrid();
    setupSearch();
    setupFilterMenu();
    showSkeletons();
    loadCategoryMenu();
    startLocalModManagerTask();

    registerAction("", brls::BUTTON_B, [this](...) {
        return handleBackOrResetSearch();
    }, true);

    setupNavigationActions();

    // Y: Switch store provider (Mods GameBanana <-> Cheats GitHub)
    if (StoreProviderRegistry::instance().providerCount() > 1) {
        auto provider = StoreProviderRegistry::instance().activeProvider();
        registerAction(brls::getStr("page/storeGameList/sourceAction", provider->displayName()), brls::BUTTON_Y, [this](...) {
            Audio::instance()->play(SoundEffect::Click);
            switchSource();
            return true;
        });
    }

    loadNextPage();
}

void StoreModList::switchSource() {
    auto next = StoreProviderRegistry::instance().cycleNextProvider();
    appLog::info("StoreModList", "Switched source to " + next->providerKey() + " for " + m_manager.gameTid());
    updateActionHint(brls::BUTTON_Y, brls::getStr("page/storeGameList/sourceAction", next->displayName()));
    brls::Application::getGlobalHintsUpdateEvent()->fire();
    m_manager.resetFilter();
    setHeaderTitle();
    loadCategoryMenu();
    reloadData();
}

void StoreModList::startLocalModManagerTask() {
    if (m_localModManager) {
        m_localManagerReady = true;
        return;
    }

    auto token = m_pageStopSource.get_token();
    m_localManagerTask = ThreadPool::instance().submitWaitable([this](std::stop_token token) {
        if (token.stop_requested()) return;
        prepareLocalModManager();
        if (token.stop_requested()) return;
        brls::sync([this, token] {
            if (token.stop_requested()) return;
            onLocalModManagerReady();
        });
    }, token);
}

void StoreModList::prepareLocalModManager() {
    if (m_localModManager) return;

    uint64_t appId = format::appIdFromHex(m_manager.gameTid());
    int idx = m_gameManager.findByAppId(appId);
    if (idx < 0) return;

    m_pageModManager.emplace(m_gameManager.games()[idx]);
    m_localModManager = &m_pageModManager.value();
}

void StoreModList::onLocalModManagerReady() {
    m_localManagerReady = true;
    tryFinishInitialLoad();
}

bool StoreModList::isFromModList() const {
    return m_fromModList;
}

void StoreModList::setupGrid() {
    m_grid->setPadding(5, 15, 5, 40);
    m_grid->registerCell("StoreModCard", StoreModCard::create);
    m_grid->onNextPage([this] {
        if (!m_loading && m_manager.hasMore()) loadNextPage();
    });
    m_grid->setFocusChangeCallback([this](size_t index) {
        m_focusedIndex = static_cast<int>(index);
        if (m_manager.storeModList().empty()) return;
        ShellState::setIndexText(std::to_string(index + 1) + " / " + std::to_string(m_manager.total()));
    });
}

void StoreModList::setQueryActionsAvailable(bool available) {
    setActionAvailable(brls::BUTTON_BACK, available);
    setActionAvailable(brls::BUTTON_X, available);
}

void StoreModList::loadNextPage() {
    m_loading = true;

    StoreModQuery query;
    query.gameTid = m_manager.gameTid();
    query.gameNameHint = m_gameName;
    query.page = m_manager.currentPage() + 1;
    query.limit = 20;
    query.sort = m_manager.getSort();
    query.keyword = m_manager.getKeyword();
    query.categoryId = m_manager.getModType();
    query.switchOnly = m_manager.getSwitchOnly();

    auto provider = StoreProviderRegistry::instance().activeProvider();
    auto token = m_queryStopSource.get_token();

    ThreadPool::instance().submit([this, query = std::move(query), provider](std::stop_token token) {
        if (token.stop_requested()) return;

        auto result = provider->fetchModList(query, token);
        if (token.stop_requested()) return;
        int page = query.page;
        brls::sync([this, page, result = std::move(result), token]() mutable {
            if (token.stop_requested()) return;
            if (page == 1 && !m_localManagerReady) {
                m_pendingFirstPage = std::move(result);
                return;
            }
            onPageLoaded(std::move(result), token);
        });
    }, token);
}

void StoreModList::onPageLoaded(api::mod::ModListResult result, std::stop_token token) {
    m_loading = false;

    if (!result.success) {
        auto provider = StoreProviderRegistry::instance().activeProvider();
        appLog::warn("StoreModList", "Mod list load failed for " + m_manager.gameTid() +
                     " (source=" + (provider ? provider->providerKey() : std::string("none")) +
                     "): " + result.error);
        auto goBack = [this, token] {
            CustomDialog::close();
            if (m_manager.storeModList().empty()) {
                brls::sync([this, token] {
                    if (token.stop_requested()) return;
                    Page::popPage(PageAnimType::SlideFromRight);
                });
            }
        };
        CustomDialog::show(result.error, {{brls::getStr("page/storeModList/ok"), goBack}}, goBack);
        return;
    }

    size_t oldSize = m_manager.storeModList().size();
    bool firstPage = oldSize == 0; // first page with something to show
    m_manager.appendPage(std::move(result));
    auto& storeMods = m_manager.storeModList();

    // Every mod of the page was filtered out (PC-only): keep looking a few pages further before saying "no mods".
    // The skeletons stay on screen meanwhile.
    constexpr int MAX_EMPTY_PAGES = 6;
    if (storeMods.empty() && m_manager.hasMore() && m_manager.currentPage() < MAX_EMPTY_PAGES) {
        loadNextPage();
        return;
    }
    for (size_t i = oldSize; i < storeMods.size(); i++) {
        applyLocalState(storeMods[i]);
    }
    if (storeMods.empty()) {
        m_grid->setDataSource(nullptr);
        auto provider = StoreProviderRegistry::instance().activeProvider();
        bool showSwitchOnlyHint = provider &&
            provider->id() == StoreProviderId::GameBanana &&
            m_manager.getSwitchOnly() &&
            m_manager.getKeyword().empty();
        m_emptyHint->setText(brls::getStr(showSwitchOnlyHint
            ? "page/storeModList/noModsSwitchOnly"
            : "page/storeModList/noMods"));
        setQueryActionsAvailable(true);
        m_emptyHint->setVisibility(brls::Visibility::VISIBLE);
        ShellState::setIndexText("0 / 0");
        brls::Application::giveFocus(m_emptyHint);
        return;
    }
    m_emptyHint->setVisibility(brls::Visibility::GONE);

    if (firstPage) {
        m_grid->setFastSkeletonMode(true);
        size_t focusIndex = m_grid->getDefaultCellFocus();
        if (focusIndex >= storeMods.size()) focusIndex = storeMods.size() - 1;
        m_grid->setDefaultCellFocus(focusIndex);
        m_grid->reloadData();
        m_grid->forceRequestNextPage();
        setQueryActionsAvailable(true);
        m_grid->instantFocus(focusIndex);
    } else {
        m_grid->notifyDataChanged();
    }

    startCardLoader();
}

void StoreModList::applyLocalState(api::mod::ModList& mod) {
    mod.downloaded = false;
    mod.hasUpdate = false;

    if (!m_localModManager || mod.modId <= 0) return;

    int idx = m_localModManager->findByModID(mod.modId);
    if (idx < 0) return;

    mod.downloaded = true;

    auto& localMod = m_localModManager->mods()[idx];
    mod.hasUpdate = localMod.hasUpdate ||
                    (!localMod.fileCrc32.empty() && !mod.fileCrc32.empty() && localMod.fileCrc32 != mod.fileCrc32);
}

void StoreModList::openDetail(size_t index) {
    if (index >= m_manager.storeModList().size()) return;
    auto& mod = m_manager.storeModList()[index];
    auto onReturn = [this, index](int likes, int dislikes, int downloads, bool downloaded) {
        if (index >= m_manager.storeModList().size()) return;
        auto& mod = m_manager.storeModList()[index];
        mod.likeCount = likes;
        mod.dislikeCount = dislikes;
        mod.downloadCount = downloads;
        mod.downloaded = downloaded;
        if (downloaded) {
            prepareLocalModManager();
            applyLocalState(mod);
        }
        auto* cell = dynamic_cast<StoreModCard*>(m_grid->getGridItemByIndex(index));
        if (cell) cell->setMod(mod.modName, mod.uploadTime, mod.modType, mod.gameVersion, likes, dislikes, downloads, mod.downloaded, mod.hasUpdate);
    };
    Page::pushPage(new StoreModDetail(
        mod.modId,
        mod.externalId,
        mod.providerKey,
        m_manager.gameTid(),
        m_gameName,
        m_gameIconKey,
        m_gameManager,
        onReturn,
        m_localModManager,
        m_gameVersion,
        m_fromModList,
        false));
}

void StoreModList::reloadData() {
    m_queryStopSource.request_stop();
    m_queryStopSource = std::stop_source{};
    m_pendingFirstPage.reset();

    m_manager.reset();
    m_focusedIndex = 0;
    m_loading = false;
    m_cardLoading = false;
    m_grid->setDefaultCellFocus(0);
    m_grid->setFastSkeletonMode(false);
    showSkeletons();
    loadNextPage();
}

void StoreModList::showSkeletons() {
    m_emptyHint->setVisibility(brls::Visibility::GONE);
    ShellState::setIndexText("0 / 0");
    setQueryActionsAvailable(false);

    auto onModSelected = [this](size_t index) { openDetail(index); };
    auto* dataSource = new StoreModListDS(m_manager.storeModList(), 1, onModSelected);
    m_grid->setDataSource(dataSource);
    brls::Application::giveFocus(m_grid);
}

void StoreModList::tryFinishInitialLoad() {
    if (!m_localManagerReady || !m_pendingFirstPage) return;

    auto token = m_queryStopSource.get_token();
    auto result = std::move(m_pendingFirstPage.value());
    m_pendingFirstPage.reset();
    onPageLoaded(std::move(result), token);
}

void StoreModList::startCardLoader() {
    if (m_cardLoading) return;
    m_cardLoading = true;
    submitNextCard();
}

void StoreModList::submitNextCard() {
    auto& list = m_manager.storeModList();

    size_t modIdx = list.size();
    int bestDist = INT_MAX;
    for (size_t index = 0; index < list.size(); index++) {
        if (!list[index].isPending) continue;
        int dist = std::abs(static_cast<int>(index) - m_focusedIndex);
        if (dist < bestDist) {
            bestDist = dist;
            modIdx = index;
        }
    }
    if (modIdx == list.size()) {
        m_cardLoading = false;
        // Ensure grid interaction is always unlocked once all cards are visible
        m_grid->setInteractionLocked(false);
        return;
    }

    auto token = m_queryStopSource.get_token();
    FrameQueue::enqueue(token, [this, modIdx] {
        showCard(modIdx);
    });
}

void StoreModList::showCard(size_t index) {
    if (index >= m_manager.storeModList().size()) return;
    m_manager.storeModList()[index].isPending = false;
    m_grid->reloadItem(index);
    submitNextCard();
}

bool StoreModList::handleBackOrResetSearch() {
    if (!m_manager.getKeyword().empty()) {
        Audio::instance()->play(SoundEffect::Click);
        m_manager.setKeyword("");
        setHeaderTitle();
        reloadData();
    } else {
        Audio::instance()->play(SoundEffect::Enter);
        auto* pageHost = dynamic_cast<PageHost*>(getParent());
        auto* previousPage = pageHost ? pageHost->getPreviousPage() : nullptr;
        if (dynamic_cast<StoreGameList*>(previousPage)) Page::popPage();
        else Page::popPage(PageAnimType::SlideFromRight);
    }
    return true;
}

void StoreModList::setupSearch() {
    registerAction(brls::getStr("page/storeModList/searchAction"), brls::BUTTON_BACK, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        KeyboardInput::show([this](std::string result) {
            if (result == m_manager.getKeyword()) return;
            m_manager.setKeyword(result);
            setHeaderTitle();
            reloadData();
        }, brls::getStr("page/storeModList/searchPlaceholder"), 50);
        return true;
    });
}

void StoreModList::setupFilterMenu() {
    m_filterMenu.setIcon(format::themedIconPath("img/menu/filter"));
    m_sortMenu.setIcon(format::themedIconPath("img/menu/sortType"));
    m_categoryMenu.setIcon(format::themedIconPath("img/menu/type"));

    if (StoreProviderRegistry::instance().providerCount() > 1) {
        m_sourceMenu.setIcon(format::themedIconPath("img/menu/onlineFetch"));
        for (const auto& prov : StoreProviderRegistry::instance().providers()) {
            auto provId = prov->id();
            auto& item = m_sourceMenu.addRadio(prov->displayName(), "");
            const char* provIcon = "img/menu/onlineFetch";
            if (provId == StoreProviderId::GitHubCheats) provIcon = "img/menu/cheats";
            else if (provId != StoreProviderId::GameBanana && provId != StoreProviderId::Stub) provIcon = "img/menu/type";
            item.setIcon(format::themedIconPath(provIcon));
            item.setSelected([provId] { return StoreProviderRegistry::instance().activeProvider()->id() == provId; });
            item.onSelected([this, provId] {
                if (StoreProviderRegistry::instance().activeProvider()->id() == provId) return;
                StoreProviderRegistry::instance().setActiveProvider(provId);
                auto active = StoreProviderRegistry::instance().activeProvider();
                updateActionHint(brls::BUTTON_Y, brls::getStr("page/storeGameList/sourceAction", active->displayName()));
                brls::Application::getGlobalHintsUpdateEvent()->fire();
                m_manager.resetFilter();
                setHeaderTitle();
                loadCategoryMenu();
                m_filterDirty = true;
            });
            item.setBack();
        }

        auto& sourceEntry = m_filterMenu.addSubmenu(brls::getStr("page/storeGameList/sourceTitle"), brls::getStr("page/storeGameList/sourceDesc"));
        sourceEntry.setIcon(format::themedIconPath("img/menu/onlineFetch"));
        sourceEntry.setBadge([] { return StoreProviderRegistry::instance().activeProvider()->displayName(); });
        sourceEntry.setPage(m_sourceMenu);
    }

    // Sort submenu
    for (auto& option : sortOptions()) {
        auto& item = m_sortMenu.addRadio(option.label, option.hint);
        item.setIcon(sortIcon(option.value));
        item.setSelected([this, value = option.value] { return m_manager.getSort() == value; });
        item.onSelected([this, value = option.value] {
            if (m_manager.getSort() == value) return;
            m_manager.setSort(value);
            m_filterDirty = true;
        });
        item.setBack();
    }

    m_filterMenu.setShowFakeHighlight([this] { return !m_manager.storeModList().empty(); });
    m_filterMenu.setOnDismiss([this] {
        if (m_filterDirty) {
            m_filterDirty = false;
            reloadData();
        }
    });

    auto& sortEntry = m_filterMenu.addSubmenu(brls::getStr("page/storeModList/sortEntry"), brls::getStr("page/storeModList/sortEntryDesc"));
    sortEntry.setIcon(format::themedIconPath("img/menu/sortType"));
    sortEntry.setBadge([this] { return sortLabel(m_manager.getSort()); });
    sortEntry.setDisabled([] { return !StoreProviderRegistry::instance().activeProvider()->supportsSorting(); });
    sortEntry.setPage(m_sortMenu);

    auto& catEntry = m_filterMenu.addSubmenu(brls::getStr("page/storeModList/typeEntry"), brls::getStr("page/storeModList/typeEntryDesc"));
    catEntry.setIcon(format::themedIconPath("img/menu/type"));
    catEntry.setBadge([this] {
        if (m_manager.getCategoryLabel().empty()) return brls::getStr("page/storeModList/typeAll");
        return m_manager.getCategoryLabel();
    });
    catEntry.setDisabled([this] {
        return !m_categoriesLoaded || !StoreProviderRegistry::instance().activeProvider()->supportsCategories();
    });
    catEntry.setPage(m_categoryMenu);
    m_categoryEntry = &catEntry;

    auto& switchOnlyItem = m_filterMenu.addSwitch(
        brls::getStr("page/storeModList/switchOnly"),
        brls::getStr("page/storeModList/switchOnlyDesc"));
    switchOnlyItem.setIcon(format::themedIconPath("img/menu/filter"));
    switchOnlyItem.setState([this] { return m_manager.getSwitchOnly(); });
    switchOnlyItem.setDisableConfirmation(brls::getStr("page/storeModList/switchOnlyDisableWarn"));
    switchOnlyItem.setDisabled([] {
        auto active = StoreProviderRegistry::instance().activeProvider();
        return !active || active->id() != StoreProviderId::GameBanana;
    });
    switchOnlyItem.setTask([this](bool value) {
        Settings::setBool("Store", "switchOnly", value);
        appLog::info("StoreModList", std::string("switchOnly toggled -> ") + (value ? "true" : "false"));
        brls::sync([this, value] {
            if (m_manager.getSwitchOnly() == value) return;
            m_manager.setSwitchOnly(value);
            setHeaderTitle();
            m_filterDirty = true;
        });
    });

    auto& refreshItem = m_filterMenu.addAction(
        brls::getStr("page/storeGameList/refreshSources"),
        brls::getStr("page/storeGameList/refreshSourcesDesc"));
    refreshItem.setIcon(format::themedIconPath("img/menu/onlineFetch"));
    refreshItem.setBadge("\uE14A");
    refreshItem.onSelected([this] {
        StoreProviderRegistry::instance().refreshAllProviders();
        loadCategoryMenu();
        m_filterDirty = true;
    });
    refreshItem.setBack();

    auto& resetItem = m_filterMenu.addAction(brls::getStr("page/storeModList/resetFilter"), brls::getStr("page/storeModList/resetFilterDesc"));
    resetItem.setIcon(format::themedIconPath("img/menu/restoreTitle"));
    resetItem.setBadge("\uE14A");
    resetItem.setDisabled([this] {
        auto active = StoreProviderRegistry::instance().activeProvider();
        bool isGameBanana = active && active->id() == StoreProviderId::GameBanana;
        bool switchDefault = !isGameBanana || m_manager.getSwitchOnly();
        return m_manager.getSort() == "latest" && m_manager.getModType().empty() && switchDefault;
    });
    resetItem.onSelected([this] {
        m_manager.resetFilter();
        auto active = StoreProviderRegistry::instance().activeProvider();
        if (active && active->id() == StoreProviderId::GameBanana && !m_manager.getSwitchOnly()) {
            m_manager.setSwitchOnly(true);
            Settings::setBool("Store", "switchOnly", true);
            setHeaderTitle();
        }
        m_filterDirty = true;
    });
    resetItem.setBack();

    registerAction(brls::getStr("page/storeModList/filterAction"), brls::BUTTON_X, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        m_filterMenu.show();
        return true;
    });
}

void StoreModList::loadCategoryMenu() {
    m_categoriesLoaded = false;
    auto provider = StoreProviderRegistry::instance().activeProvider();
    if (!provider || !provider->supportsCategories()) return;

    auto gameTid = m_manager.gameTid();
    auto gameName = m_gameName;
    auto token = m_pageStopSource.get_token();
    ThreadPool::instance().submit([this, gameTid, gameName, provider](std::stop_token token) {
        if (token.stop_requested()) return;

        auto result = provider->fetchCategories(gameTid, gameName, token);
        if (token.stop_requested()) return;
        auto requestedProviderId = provider->id();
        brls::sync([this, result = std::move(result), requestedProviderId, token]() mutable {
            if (token.stop_requested()) return;
            auto active = StoreProviderRegistry::instance().activeProvider();
            if (!active || active->id() != requestedProviderId) return;
            if (!result.success) return;

            m_categoryMenu = ContextMenuPage(brls::getStr("page/storeModList/typeMenuTitle"));
            m_categoryMenu.setIcon(format::themedIconPath("img/menu/type"));

            auto& allItem = m_categoryMenu.addRadio(brls::getStr("page/storeModList/typeAll"), brls::getStr("page/storeModList/typeAllDesc"));
            allItem.setIcon(format::themedIconPath("img/menu/all"));
            allItem.setSelected([this] { return m_manager.getModType().empty(); });
            allItem.onSelected([this] {
                if (m_manager.getModType().empty()) return;
                m_manager.setCategory("", "");
                m_filterDirty = true;
            });
            allItem.setBack();

            for (const auto& cat : result.categories) {
                auto& item = m_categoryMenu.addRadio(cat.name, "");
                item.setIcon(format::themedIconPath("img/menu/type"));
                item.setSelected([this, id = cat.id] { return m_manager.getModType() == id; });
                item.onSelected([this, id = cat.id, name = cat.name] {
                    if (m_manager.getModType() == id) return;
                    m_manager.setCategory(id, name);
                    m_filterDirty = true;
                });
                item.setBack();
            }

            if (m_categoryEntry) m_categoryEntry->setPage(m_categoryMenu);
            m_categoriesLoaded = !result.categories.empty();
        });
    }, token);
}
