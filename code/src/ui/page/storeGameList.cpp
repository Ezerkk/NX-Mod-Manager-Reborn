/**
 * StoreGameList - Online store game catalog page (IModStoreProvider-backed)
 */

#include "ui/page/storeGameList.hpp"
#include "common/config.hpp"
#include "core/audio.hpp"
#include "core/frameQueue.hpp"
#include "store/storeProviderRegistry.hpp"
#include "ui/dataSource/storeGameListDS.hpp"
#include "ui/navigation/navigationGroups.hpp"
#include "ui/page/storeModList.hpp"
#include "ui/view/dialog/customDialog.hpp"
#include "ui/view/dialog/keyboardInput.hpp"
#include "ui/view/storeGameCard.hpp"
#include "utils/appLog.hpp"
#include "utils/format.hpp"
#include "utils/gameNacp.hpp"
#include "utils/threadPool.hpp"
#include <borealis/core/cache_helper.hpp>
#include <borealis/core/i18n.hpp>
#include <climits>
#include <cstdlib>
#include <utility>

StoreGameList::StoreGameList(GameManager& gameManager)
    : m_gameManager(gameManager) {
    inflateFromXMLRes("xml/view/page/storeGameList.xml");

    setHeader();
}

StoreGameList::~StoreGameList() {
    m_stopSource.request_stop();
    m_iconFileCache.save();
}

void StoreGameList::setHeader() {
    HeaderState headerState;
    headerState.setNavigation(createMainNavigationState(MainNavigationPage::StoreGameList));
    auto provider = StoreProviderRegistry::instance().activeProvider();
    headerState.setContentTitle(provider ? provider->displayName() : TID_PLACEHOLDER);
    ShellState::setHeaderState(headerState);
}

void StoreGameList::onContentAvailable() {
    m_emptyHint->setVisibility(brls::Visibility::GONE);
    m_manager.cacheInstalledTids();
    m_iconFileCache.load();
    setupGrid();
    setupSearch();
    setupFilterMenu();
    showSkeletons();

    // B: Reset search or return home
    registerAction("", brls::BUTTON_B, [this](...) {
        return handleBackOrResetSearch();
    }, true);

    // ZL: Left nav boundary
    registerAction("", brls::BUTTON_LT, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        shakeHeaderNav(false);
        return true;
    }, true);

    // ZR: Return home
    registerAction("", brls::BUTTON_RT, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        Page::popPage(PageAnimType::SlideFromRight);
        return true;
    }, true);

    // Y: Switch store provider (Mods GameBanana <-> Cheats GitHub)
    if (StoreProviderRegistry::instance().providerCount() > 1) {
        auto provider = StoreProviderRegistry::instance().activeProvider();
        registerAction(brls::getStr("page/storeGameList/sourceAction", provider->displayName()), brls::BUTTON_Y, [this](...) {
            Audio::instance()->play(SoundEffect::Click);
            switchSource();
            return true;
        });
    }

    auto activeProv = StoreProviderRegistry::instance().activeProvider();
    appLog::info("Store", "Opened StoreGameList (source=" + (activeProv ? activeProv->providerKey() : std::string("none")) + ")");
    loadNextPage();
}

void StoreGameList::switchSource() {
    auto next = StoreProviderRegistry::instance().cycleNextProvider();
    appLog::info("Store", "Switched source to " + next->providerKey());
    updateActionHint(brls::BUTTON_Y, brls::getStr("page/storeGameList/sourceAction", next->displayName()));
    brls::Application::getGlobalHintsUpdateEvent()->fire();
    ShellState::setHeaderContentTitle(next->displayName());
    reloadData();
}

void StoreGameList::setupGrid() {
    m_grid->setPadding(5, 15, 5, 40);
    m_grid->registerCell("StoreGameCard", StoreGameCard::create);
    m_grid->onNextPage([this] {
        if (!m_loading && m_manager.hasMore()) {
            loadNextPage();
        }
    });
    m_grid->setFocusChangeCallback([this](size_t index) {
        m_focusedIndex = static_cast<int>(index);
        if (m_manager.storeGameList().empty()) return;
        ShellState::setIndexText(std::to_string(index + 1) + " / " + std::to_string(m_manager.total()));
        auto provider = StoreProviderRegistry::instance().activeProvider();
        std::string prefix = provider ? (provider->displayName() + "  ·  ") : "";
        ShellState::setHeaderContentTitle(prefix + m_manager.storeGameList()[index].gameTid);
    });
}

void StoreGameList::loadNextPage() {
    m_loading = true;

    int page = m_manager.currentPage() + 1;
    auto filterMode = m_manager.getFilterMode();
    StoreGameFilter storeFilter = StoreGameFilter::All;
    if (filterMode == GameFilterMode::Installed) storeFilter = StoreGameFilter::Installed;
    else if (filterMode == GameFilterMode::NotInstalled) storeFilter = StoreGameFilter::NotInstalled;

    auto keyword = m_keyword;
    auto installedTids = m_manager.installedTids();
    auto provider = StoreProviderRegistry::instance().activeProvider();
    auto token = m_stopSource.get_token();

    ThreadPool::instance().submit([this, page, storeFilter, keyword, installedTids = std::move(installedTids), provider](std::stop_token token) {
        if (token.stop_requested()) return;

        auto result = provider->fetchGameList(page, 20, keyword, storeFilter, installedTids, token);
        if (token.stop_requested()) return;

        brls::sync([this, result = std::move(result), token]() mutable {
            if (token.stop_requested()) return;
            onPageLoaded(std::move(result));
        });
    }, token);
}

bool StoreGameList::handleBackOrResetSearch() {
    if (!m_keyword.empty()) {
        Audio::instance()->play(SoundEffect::Click);
        m_keyword.clear();
        reloadData();
    } else {
        Audio::instance()->play(SoundEffect::Enter);
        Page::popPage(PageAnimType::SlideFromRight);
    }
    return true;
}

void StoreGameList::setupSearch() {
    registerAction(brls::getStr("page/storeGameList/searchAction"), brls::BUTTON_BACK, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        KeyboardInput::show([this](std::string result) {
            if (result == m_keyword) return;
            m_keyword = result;
            reloadData();
        }, brls::getStr("page/storeGameList/searchPlaceholder"), 50);
        return true;
    });
}

void StoreGameList::setupFilterMenu() {
    m_filterMenu.setIcon(format::themedIconPath("img/menu/filter"));
    m_filterMenu.setShowFakeHighlight([this] { return !m_manager.storeGameList().empty(); });

    if (StoreProviderRegistry::instance().providerCount() > 1) {
        m_sourceMenu.setIcon(format::themedIconPath("img/menu/onlineFetch"));
        for (const auto& prov : StoreProviderRegistry::instance().providers()) {
            auto provId = prov->id();
            auto& item = m_sourceMenu.addRadio(prov->displayName(), "");
            const char* provIcon = "img/menu/onlineFetch";
            if (provId == StoreProviderId::GitHubCheats) provIcon = "img/menu/cheats";
            else if (provId == StoreProviderId::CucholixMods || provId == StoreProviderId::TheBoy181Mods) provIcon = "img/menu/type";
            item.setIcon(format::themedIconPath(provIcon));
            item.setSelected([provId] { return StoreProviderRegistry::instance().activeProvider()->id() == provId; });
            item.onSelected([this, provId] {
                if (StoreProviderRegistry::instance().activeProvider()->id() == provId) return;
                StoreProviderRegistry::instance().setActiveProvider(provId);
                auto active = StoreProviderRegistry::instance().activeProvider();
                appLog::info("Store", "Switched source via menu to " + active->providerKey());
                updateActionHint(brls::BUTTON_Y, brls::getStr("page/storeGameList/sourceAction", active->displayName()));
                brls::Application::getGlobalHintsUpdateEvent()->fire();
                ShellState::setHeaderContentTitle(active->displayName());
                reloadData();
            });
            item.setBack();
        }

        auto& sourceEntry = m_filterMenu.addSubmenu(brls::getStr("page/storeGameList/sourceTitle"), brls::getStr("page/storeGameList/sourceDesc"));
        sourceEntry.setIcon(format::themedIconPath("img/menu/onlineFetch"));
        sourceEntry.setBadge([] { return StoreProviderRegistry::instance().activeProvider()->displayName(); });
        sourceEntry.setPage(m_sourceMenu);
    }

    auto addFilterItem = [this](const std::string& key, const std::string& descKey, const std::string& icon, GameFilterMode mode) {
        auto& item = m_filterMenu.addRadio(brls::getStr(key), brls::getStr(descKey));
        item.setIcon(format::themedIconPath(icon));
        item.setSelected([this, mode] { return m_manager.getFilterMode() == mode; });
        item.onSelected([this, mode] {
            if (m_manager.getFilterMode() == mode) return;
            m_manager.setFilterMode(mode);
            reloadData();
        });
    };

    addFilterItem("page/storeGameList/filterAll", "page/storeGameList/filterAllDesc", "img/menu/all", GameFilterMode::All);
    addFilterItem("page/storeGameList/filterInstalled", "page/storeGameList/filterInstalledDesc", "img/menu/installed", GameFilterMode::Installed);
    addFilterItem("page/storeGameList/filterNotInstalled", "page/storeGameList/filterNotInstalledDesc", "img/menu/notInstalled", GameFilterMode::NotInstalled);

    auto& refreshItem = m_filterMenu.addAction(
        brls::getStr("page/storeGameList/refreshSources"),
        brls::getStr("page/storeGameList/refreshSourcesDesc"));
    refreshItem.setIcon(format::themedIconPath("img/menu/onlineFetch"));
    refreshItem.setBadge("\uE14A");
    refreshItem.onSelected([this] {
        StoreProviderRegistry::instance().refreshAllProviders();
        reloadData();
    });

    registerAction(brls::getStr("page/storeGameList/filterAction"), brls::BUTTON_X, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        m_filterMenu.show();
        return true;
    });
}

void StoreGameList::reloadData() {
    m_stopSource.request_stop();
    m_stopSource = std::stop_source{};

    m_manager.reset();
    m_pendingDownloads.clear();
    m_focusedIndex = 0;
    m_activeDownloads = 0;
    m_loading = false;
    m_iconLoading = false;
    m_iconChecking = false;
    m_grid->setDefaultCellFocus(0);
    showSkeletons();
    loadNextPage();
}

void StoreGameList::showSkeletons() {
    m_emptyHint->setVisibility(brls::Visibility::GONE);
    ShellState::setIndexText("0 / 0");
    auto provider = StoreProviderRegistry::instance().activeProvider();
    ShellState::setHeaderContentTitle(provider ? provider->displayName() : TID_PLACEHOLDER);
    setActionAvailable(brls::BUTTON_BACK, false);
    setActionAvailable(brls::BUTTON_X, false);

    auto onTextureMissing = [this](std::string key) { queueCardReload(std::move(key)); };
    auto onGameSelected = [this](size_t index) { onGameCardClicked(index); };
    auto* dataSource = new StoreGameListDS(m_manager.storeGameList(), 15, onTextureMissing, onGameSelected);
    m_grid->setDataSource(dataSource);
    brls::Application::giveFocus(m_grid);
}

void StoreGameList::startIconLoader() {
    if (m_iconLoading) return;
    m_iconLoading = true;
    submitNextIcon();
}

void StoreGameList::submitNextIcon() {
    auto& list = m_manager.storeGameList();

    size_t gameIdx = list.size();
    int bestDist = INT_MAX;
    for (size_t index = 0; index < list.size(); index++) {
        if (!list[index].isPending || list[index].isLoading) continue;
        int dist = std::abs(static_cast<int>(index) - m_focusedIndex);
        if (dist < bestDist) {
            bestDist = dist;
            gameIdx = index;
        }
    }
    if (gameIdx == list.size()) {
        m_iconLoading = false;
        return;
    }

    std::string tid = list[gameIdx].gameTid;
    bool isInstalled = list[gameIdx].installed;
    list[gameIdx].isLoading = true;
    auto token = m_stopSource.get_token();
    FrameQueue::enqueue(token, [this, tid = std::move(tid), isInstalled] {
        auto& textureCache = brls::TextureCache::instance();
        std::string key = "S" + tid;
        int iconId = textureCache.getCache(key);
        if (iconId > 0) {
            showCard(tid, iconId);
            scheduleNetworkTasks();
            submitNextIcon();
            return;
        }

        auto token = m_stopSource.get_token();
        ThreadPool::instance().submit([this, tid, isInstalled](std::stop_token token) {
            if (token.stop_requested()) return;

            imageDecoder::DecodedImage image;
            // Installed games can use their official Switch NACP icon immediately with zero network
            if (isInstalled) {
                uint64_t appId = format::appIdFromHex(tid);
                if (appId != 0) {
                    auto meta = gameNacp::getGameNACP(appId);
                    if (!meta.icon.empty()) {
                        image = imageDecoder::decodeAuto(meta.icon.data(), meta.icon.size(), 256, 256);
                    }
                }
            }
            if (token.stop_requested()) return;

            if (image.pixels.empty()) {
                auto data = StoreGameIconCache::readIcon(tid);
                if (!data.empty()) image = imageDecoder::decodeAuto(data.data(), data.size(), 256, 256);
            }
            if (token.stop_requested()) return;

            if (image.width > 0 && image.height > 0 && !image.pixels.empty()) {
                FrameQueue::enqueue(token, [this, tid, image = std::move(image)] { applyLocalIcon(tid, image); });
                return;
            }

            brls::sync([this, tid, token] {
                if (token.stop_requested()) return;
                queueIconDownload(tid);
            });
        }, token);
    });
}

void StoreGameList::queueIconDownload(std::string tid) {
    m_pendingDownloads.insert(std::move(tid));
    scheduleNetworkTasks();
    submitNextIcon();
}

void StoreGameList::queueCardReload(std::string key) {
    if (key.size() <= 1) return;
    std::string tid = key.substr(1);
    int gameIdx = m_manager.findByTid(tid);
    if (gameIdx < 0) return;
    auto& game = m_manager.storeGameList()[gameIdx];
    game.iconKey.clear();
    game.isPending = true;
    game.isLoading = false;
    startIconLoader();
}

int StoreGameList::loadGameIcon(const std::string& key, const imageDecoder::DecodedImage& image) {
    auto& textureCache = brls::TextureCache::instance();
    int iconId = textureCache.getCache(key);
    if (iconId > 0 || image.width <= 0 || image.height <= 0 || image.pixels.empty()) return iconId;

    iconId = nvgCreateImageRGBA(brls::Application::getNVGContext(), image.width, image.height, 0, image.pixels.data());
    if (iconId > 0) textureCache.addCache(key, iconId);
    return iconId;
}

void StoreGameList::applyLocalIcon(const std::string& tid, const imageDecoder::DecodedImage& image) {
    int iconId = loadGameIcon("S" + tid, image);
    showCard(tid, iconId);
    scheduleNetworkTasks();
    submitNextIcon();
}

void StoreGameList::showCard(const std::string& tid, int iconId) {
    int gameIdx = m_manager.findByTid(tid);
    if (gameIdx < 0) {
        if (iconId > 0) brls::TextureCache::instance().removeCache(iconId);
        return;
    }
    auto& game = m_manager.storeGameList()[gameIdx];
    game.iconKey = iconId > 0 ? "S" + tid : "";
    game.isPending = false;
    game.isLoading = false;
    m_grid->reloadItem(static_cast<size_t>(gameIdx));
    if (iconId > 0) brls::TextureCache::instance().removeCache(iconId);
}

void StoreGameList::scheduleNetworkTasks() {
    auto& list = m_manager.storeGameList();
    while (m_activeDownloads < 2) {
        std::string downloadTid;
        int bestDist = INT_MAX;
        for (size_t index = 0; index < list.size(); index++) {
            if (m_pendingDownloads.count(list[index].gameTid) == 0) continue;
            int dist = std::abs(static_cast<int>(index) - m_focusedIndex);
            if (dist < bestDist) {
                bestDist = dist;
                downloadTid = list[index].gameTid;
            }
        }

        if (downloadTid.empty()) return;
        m_pendingDownloads.erase(downloadTid);
        m_activeDownloads++;
        submitIconDownload(std::move(downloadTid));
    }
}

void StoreGameList::submitIconDownload(std::string tid) {
    auto token = m_stopSource.get_token();
    auto provider = StoreProviderRegistry::instance().activeProvider();
    ThreadPool::instance().submit([this, tid = std::move(tid), provider](std::stop_token token) {
        if (token.stop_requested()) return;

        auto result = provider->fetchGameIcon(tid, {}, token);
        bool success = result.success && result.hasData && !result.data.empty();
        imageDecoder::DecodedImage image;
        if (success) {
            StoreGameIconCache::writeIcon(tid, result.data);
            image = imageDecoder::decodeAuto(result.data.data(), result.data.size(), 256, 256);
            success = image.width > 0 && image.height > 0 && !image.pixels.empty();
        }
        if (token.stop_requested()) return;

        std::string etag = std::move(result.etag);
        std::string lastModified = std::move(result.lastModified);
        brls::sync([this, tid = std::move(tid), success, etag = std::move(etag), lastModified = std::move(lastModified), image = std::move(image), token]() mutable {
            if (token.stop_requested()) return;
            if (success) m_iconFileCache.updateMetadata(tid, etag, lastModified);
            FrameQueue::enqueue(token, [this, tid = std::move(tid), success, image = std::move(image)] { applyDownloadResult(tid, success, image); });
        });
    }, token);
}

void StoreGameList::submitIconValidation(std::string, api::game::IconCacheValidator) {
    m_iconChecking = false;
}

void StoreGameList::applyDownloadResult(const std::string& tid, bool success, const imageDecoder::DecodedImage& image) {
    int iconId = success ? loadGameIcon("S" + tid, image) : 0;
    showCard(tid, iconId);
    if (success) m_checkedIcons.insert(tid);
    m_activeDownloads--;
    scheduleNetworkTasks();
}

void StoreGameList::onPageLoaded(api::game::GameListResult result) {
    m_loading = false;
    if (!result.success) {
        auto provider = StoreProviderRegistry::instance().activeProvider();
        appLog::warn("Store", "StoreGameList load failed (source=" +
                     (provider ? provider->providerKey() : std::string("none")) + "): " + result.error);
        auto token = m_stopSource.get_token();
        auto goBack = [this, token] {
            CustomDialog::close();
            if (token.stop_requested()) return;
            if (m_manager.storeGameList().empty()) {
                brls::sync([this, token] {
                    if (token.stop_requested()) return;
                    Page::popPage(PageAnimType::SlideFromRight);
                });
            }
        };
        CustomDialog::show(result.error, {{brls::getStr("page/storeGameList/ok"), goBack}}, goBack);
        return;
    }

    bool firstPage = m_manager.currentPage() == 0;
    m_manager.appendPage(std::move(result));
    auto& list = m_manager.storeGameList();
    if (list.empty()) {
        m_grid->setDataSource(nullptr);
        setActionAvailable(brls::BUTTON_BACK, true);
        setActionAvailable(brls::BUTTON_X, true);
        m_emptyHint->setVisibility(brls::Visibility::VISIBLE);
        auto provider = StoreProviderRegistry::instance().activeProvider();
        ShellState::setHeaderContentTitle(provider ? provider->displayName() : TID_PLACEHOLDER);
        brls::Application::giveFocus(m_emptyHint);
        return;
    }
    m_emptyHint->setVisibility(brls::Visibility::GONE);

    if (firstPage) {
        size_t focusIndex = m_grid->getDefaultCellFocus();
        if (focusIndex >= list.size()) focusIndex = list.size() - 1;
        m_grid->setDefaultCellFocus(focusIndex);
        m_grid->reloadData();
        m_grid->forceRequestNextPage();
        setActionAvailable(brls::BUTTON_BACK, true);
        setActionAvailable(brls::BUTTON_X, true);
        m_grid->instantFocus(focusIndex);
    } else {
        m_grid->notifyDataChanged();
    }

    startIconLoader();
}

void StoreGameList::onGameCardClicked(size_t index) {
    if (index >= m_manager.storeGameList().size()) return;
    auto& game = m_manager.storeGameList()[index];
    std::string version = m_manager.getLocalVersion(index);

    Page::pushPage(new StoreModList(game.gameTid, game.gameName, game.iconKey, m_gameManager, nullptr, version));
}
