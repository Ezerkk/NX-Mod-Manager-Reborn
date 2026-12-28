/**
 * StoreModDetail implementation (IModStoreProvider-backed)
 */

#include "ui/page/storeModDetail.hpp"
#include "common/config.hpp"
#include "common/modInfo.hpp"
#include "core/audio.hpp"
#include "core/device.hpp"
#include "core/frameQueue.hpp"
#include "store/storeProviderRegistry.hpp"
#include "ui/core/pageHost.hpp"
#include "ui/dataSource/storeFileListDS.hpp"
#include "ui/navigation/navigationGroups.hpp"
#include "ui/page/modList.hpp"
#include "ui/page/storeModList.hpp"
#include "ui/view/contextMenu.hpp"
#include "ui/view/dialog/customDialog.hpp"
#include "ui/view/dialog/progressDialog.hpp"
#include "ui/view/dialog/scrollDialog.hpp"
#include "ui/view/imageViewer.hpp"
#include "ui/view/qrCodeView.hpp"
#include "ui/view/storeFileCard.hpp"
#include "utils/appLog.hpp"
#include "utils/archiveExtractor.hpp"
#include "utils/format.hpp"
#include "utils/fsHelper.hpp"
#include "utils/textClean.hpp"
#include "utils/threadPool.hpp"
#include "store/patchRepoPath.hpp"
#include "utils/zipReader.hpp"
#include <borealis/core/cache_helper.hpp>
#include <borealis/core/i18n.hpp>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <cstdio>
#include <yoga/Yoga.h>
#include <strings.h>

StoreModDetail::StoreModDetail(
    int modId,
    std::string externalId,
    std::string providerKey,
    std::string gameTid,
    std::string gameName,
    std::string gameIconKey,
    GameManager& gameManager,
    ReturnCallback onReturn,
    ModManager* localModManager,
    std::string gameVersion,
    bool fromModList,
    bool directFromModList)
    : m_manager(modId, std::move(externalId), std::move(providerKey), std::move(gameTid))
    , m_gameName(std::move(gameName))
    , m_gameIconKey(std::move(gameIconKey))
    , m_gameManager(gameManager)
    , m_onReturn(std::move(onReturn))
    , m_localModManager(localModManager)
    , m_gameVersion(std::move(gameVersion))
    , m_fromModList(fromModList)
    , m_directFromModList(directFromModList) {
    inflateFromXMLRes("xml/view/page/storeModDetail.xml");

    m_focusChangedSubscription = brls::Application::getGlobalFocusChangeEvent()->subscribe([this](brls::View* focusedView) {
        for (auto* view = focusedView; view; view = view->getParent()) {
            if (view == m_fileGrid) return;
        }
        ShellState::setIndexText("");
    });

    setHeader();
}

StoreModDetail::~StoreModDetail() {
    brls::Application::getGlobalFocusChangeEvent()->unsubscribe(m_focusChangedSubscription);
    m_stopSource.request_stop();
    m_bgStopSource.request_stop();
    m_downloadStop.request_stop();

    // Explicitly clear screenshot textures to keep RAM usage minimal (especially in Applet Mode)
    m_screenshot1->clear();
    m_screenshot2->clear();

    // Do not invoke parent callback during full app teardown (parent page may already be destroying)
    if (m_onReturn && m_detailLoaded && !config::isAppExiting()) {
        auto& d = m_manager.getDetail();
        m_onReturn(d.likeCount, d.dislikeCount, d.downloadCount, d.downloaded);
    }
}

/** @brief "These files are older than the last update" notice (the update may only exist on the author's own site) */
static std::string filesBehindUpdateNote(const api::mod::ModDetail& detail) {
    std::string newestFile;
    for (const auto& f : detail.files) {
        if (f.dateAdded > newestFile) newestFile = f.dateAdded;
    }
    std::string version = detail.modVersion.empty() ? std::string("?") : format::cleanVersion(detail.modVersion);
    return "[!] " + brls::getStr("page/storeModDetail/filesBehindUpdate", version, format::timeAgo(detail.latestUpdateTime),
                                 newestFile.empty() ? std::string("?") : format::timeAgo(newestFile));
}

void StoreModDetail::setHeader() {
    TitleState titleState;
    titleState.iconTextureKey = m_gameIconKey;
    titleState.iconPath = config::defaultGameIconResource;
    titleState.title = m_gameName;
    titleState.subtitle = brls::getStr("page/storeModDetail/notInstalled");
    if (m_gameVersion != "...") titleState.subtitle = brls::getStr("page/storeModDetail/localVersion", format::cleanVersion(m_gameVersion));

    HeaderState headerState;
    if (m_directFromModList) headerState.setNavigation(createModNavigationState(ModNavigationPage::StoreModDetail));
    headerState.setTitle(titleState);
    ShellState::setHeaderState(headerState);
}

void StoreModDetail::setupNavigationActions() {
    if (!m_directFromModList) return;

    registerAction("", brls::BUTTON_LT, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        popFromDetail(1);
        return true;
    }, true);

    registerAction("", brls::BUTTON_RT, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        shakeHeaderNav(true);
        return true;
    }, true);
}

void StoreModDetail::onContentAvailable() {
    setupLeftCard();
    setupScreenshots();
    setupButtons();
    setupFileGrid();

    registerAction("", brls::BUTTON_B, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        popFromDetail(1);
        return true;
    }, true);

    setupNavigationActions();

    // Y: Changelog (if present)
    registerAction(brls::getStr("page/storeModDetail/changelogBtn"), brls::BUTTON_Y, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        showChangelogDialog();
        return true;
    });
    setActionAvailable(brls::BUTTON_Y, false);

    // X: View author / mod page QR code
    registerAction(brls::getStr("page/storeModDetail/viewAuthor"), brls::BUTTON_X, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        auto& detail = m_manager.getDetail();
        const std::string& link = !detail.authorLink.empty() ? detail.authorLink : detail.profileUrl;
        if (!link.empty()) QrCodeView::show(link);
        return true;
    });
    setActionAvailable(brls::BUTTON_X, false);

    loadDetail();

    m_layoutReady = true;
}

void StoreModDetail::onLayout() {
    Page::onLayout();
    if (m_layoutReady) updateScrollHintVisibility();
}

void StoreModDetail::popFromDetail(int popCount) {
    auto* pageHost = dynamic_cast<PageHost*>(getParent());
    if (!pageHost) return;
    auto* previousPage = pageHost->getPreviousPage();
    auto anim = PageAnimType::SlideFromRight;
    if (popCount == 1 && dynamic_cast<StoreModList*>(previousPage)) anim = PageAnimType::None;
    else if (dynamic_cast<ModList*>(previousPage)) anim = PageAnimType::SlideFromLeft;
    Page::popPages(popCount, anim);
}

void StoreModDetail::setupLeftCard() {
    YGNodeStyleSetFlexWrap(m_tagRow->getYGNode(), YGWrapWrap);

    m_iconLike->setImageFromRes(format::themedIconPath("img/mod/like"));
    m_iconDownload->setImageFromRes(format::themedIconPath("img/mod/download"));
    m_iconTime->setImageFromRes(format::themedIconPath("img/mod/time"));

    m_scroll->setScrollingIndicatorVisible(false);
    m_scrollHint->setVisibility(brls::Visibility::INVISIBLE);
    m_leftCard->getFocusEvent()->subscribe([this](brls::View*) {
        m_scroll->setScrollingIndicatorVisible(true);
        updateScrollHintVisibility();
    });
    m_leftCard->getFocusLostEvent()->subscribe([this](brls::View*) {
        m_scroll->setScrollingIndicatorVisible(false);
        updateScrollHintVisibility();
    });

    m_leftCard->registerAction("", brls::BUTTON_NAV_RIGHT, [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        if (m_screenshot1->isFocusable()) brls::Application::giveFocus(m_screenshot1);
        else if (m_screenshot2->isFocusable()) brls::Application::giveFocus(m_screenshot2);
        else brls::Application::giveFocus(m_buttonDownload);
        return true;
    }, true);

    m_leftCard->registerAction("", brls::BUTTON_NAV_LEFT, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        m_leftCard->shakeHighlight(brls::FocusDirection::LEFT);
        return true;
    }, true);

    m_leftCard->registerAction("", brls::BUTTON_NAV_DOWN, [this](...) {
        float cur = m_scroll->getContentOffsetY();
        m_scroll->setContentOffsetY(cur + 60.0f, true);
        return true;
    }, true, true);
    m_leftCard->registerAction("", brls::BUTTON_NAV_UP, [this](...) {
        float cur = m_scroll->getContentOffsetY();
        m_scroll->setContentOffsetY(cur - 60.0f, true);
        return true;
    }, true, true);
}

void StoreModDetail::setupScreenshots() {
    brls::Image* screenshots[] = { m_screenshot1, m_screenshot2 };

    auto screenshotRight = [this](...) {
        if (m_fileGrid->getVisibility() == brls::Visibility::VISIBLE) {
            Audio::instance()->play(SoundEffect::Focus);
            brls::Application::giveFocus(m_fileGrid);
        } else {
            Audio::instance()->play(SoundEffect::FocusLimit);
            brls::Application::getCurrentFocus()->shakeHighlight(brls::FocusDirection::RIGHT);
        }
        return true;
    };
    auto screenshotLeft = [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        brls::Application::giveFocus(m_leftCard);
        return true;
    };

    for (int i = 0; i < 2; i++) {
        screenshots[i]->registerAction("", brls::BUTTON_NAV_RIGHT, screenshotRight, true);
        screenshots[i]->registerAction("", brls::BUTTON_NAV_LEFT, screenshotLeft, true);

        screenshots[i]->registerAction("", brls::BUTTON_A, [this, i](...) {
            std::vector<int> textureIds;
            std::vector<brls::Image*> sourceImages;
            if (m_screenshot1->isFocusable()) {
                textureIds.push_back(m_screenshot1->getTexture());
                sourceImages.push_back(m_screenshot1);
            }
            if (m_screenshot2->isFocusable()) {
                textureIds.push_back(m_screenshot2->getTexture());
                sourceImages.push_back(m_screenshot2);
            }
            if (textureIds.empty()) return true;
            int startIdx = (i == 0) ? 0 : static_cast<int>(textureIds.size()) - 1;
            Audio::instance()->play(SoundEffect::Enter);
            ImageViewer::open(textureIds, sourceImages, startIdx);
            return true;
        }, true);

        screenshots[i]->addGestureRecognizer(new brls::TapGestureRecognizer(screenshots[i]));
    }

    m_screenshot1->registerAction("", brls::BUTTON_NAV_UP, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        m_screenshot1->shakeHighlight(brls::FocusDirection::UP);
        return true;
    }, true);
    m_screenshot2->registerAction("", brls::BUTTON_NAV_UP, [this](...) {
        if (m_screenshot1->isFocusable()) {
            Audio::instance()->play(SoundEffect::Focus);
            brls::Application::giveFocus(m_screenshot1);
        } else {
            Audio::instance()->play(SoundEffect::FocusLimit);
            m_screenshot2->shakeHighlight(brls::FocusDirection::UP);
        }
        return true;
    }, true);

    m_screenshot1->registerAction("", brls::BUTTON_NAV_DOWN, [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        brls::Application::giveFocus(m_screenshot2->isFocusable() ? static_cast<brls::View*>(m_screenshot2) : m_buttonDownload);
        return true;
    }, true);
    m_screenshot2->registerAction("", brls::BUTTON_NAV_DOWN, [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        brls::Application::giveFocus(m_buttonDownload);
        return true;
    }, true);
}

void StoreModDetail::setupButtons() {
    m_buttonDownload->registerAction("", brls::BUTTON_A, [this](...) {
        Audio::instance()->play(SoundEffect::Enter);
        if (m_detailLoaded) onDownloadAction();
        return true;
    }, true);

    m_buttonDownload->registerAction("", brls::BUTTON_NAV_UP, [this](...) {
        if (m_screenshot2->isFocusable()) {
            Audio::instance()->play(SoundEffect::Focus);
            brls::Application::giveFocus(m_screenshot2);
        } else if (m_screenshot1->isFocusable()) {
            Audio::instance()->play(SoundEffect::Focus);
            brls::Application::giveFocus(m_screenshot1);
        } else {
            Audio::instance()->play(SoundEffect::FocusLimit);
            m_buttonDownload->shakeHighlight(brls::FocusDirection::UP);
        }
        return true;
    }, true);

    m_buttonDownload->registerAction("", brls::BUTTON_NAV_DOWN, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        m_buttonDownload->shakeHighlight(brls::FocusDirection::DOWN);
        return true;
    }, true);

    m_buttonDownload->registerAction("", brls::BUTTON_NAV_LEFT, [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        brls::Application::giveFocus(m_leftCard);
        return true;
    }, true);

    m_buttonDownload->registerAction("", brls::BUTTON_NAV_RIGHT, [this](...) {
        if (m_fileGrid->getVisibility() == brls::Visibility::VISIBLE) {
            Audio::instance()->play(SoundEffect::Focus);
            brls::Application::giveFocus(m_fileGrid);
        } else {
            Audio::instance()->play(SoundEffect::FocusLimit);
            m_buttonDownload->shakeHighlight(brls::FocusDirection::RIGHT);
        }
        return true;
    }, true);
}

void StoreModDetail::setupFileGrid() {
    m_fileGrid->setPadding(5, 0, 5, 0);
    m_fileGrid->registerCell("StoreFileCard", StoreFileCard::create);
    m_fileGrid->setScrollingIndicatorVisible(false);
    m_fileGrid->setFocusChangeCallback([this](size_t index) {
        auto& files = m_manager.getDetail().files;
        if (!files.empty()) {
            ShellState::setIndexText(std::to_string(index + 1) + " / " + std::to_string(files.size()));
        }
    });

    m_fileGrid->registerAction("", brls::BUTTON_NAV_LEFT, [this](...) {
        Audio::instance()->play(SoundEffect::Focus);
        auto* target = m_middleCard->getDefaultFocus();
        if (target == m_screenshot1 || target == m_screenshot2 || target == m_buttonDownload) brls::Application::giveFocus(target);
        else if (m_screenshot1->isFocusable()) brls::Application::giveFocus(m_screenshot1);
        else if (m_screenshot2->isFocusable()) brls::Application::giveFocus(m_screenshot2);
        else brls::Application::giveFocus(m_buttonDownload);
        return true;
    }, true);

    m_fileGrid->registerAction("", brls::BUTTON_NAV_RIGHT, [this](...) {
        Audio::instance()->play(SoundEffect::FocusLimit);
        brls::Application::getCurrentFocus()->shakeHighlight(brls::FocusDirection::RIGHT);
        return true;
    }, true);
}

void StoreModDetail::loadDetail() {
    StoreModDetailRequest req;
    req.modId = m_manager.modId();
    req.externalId = m_manager.externalId();
    req.gameTid = m_manager.gameTid();
    req.gameNameHint = m_gameName;

    auto provider = StoreProviderRegistry::instance().providerByKey(m_manager.providerKey());
    auto token = m_stopSource.get_token();
    ThreadPool::instance().submit([this, req = std::move(req), provider](std::stop_token token) {
        auto result = provider->fetchModDetail(req, token);
        if (token.stop_requested()) return;
        brls::sync([this, result = std::move(result), token]() mutable {
            if (token.stop_requested()) return;
            if (!result.success) {
                appLog::warn("StoreModDetail", "Detail load failed for " + m_manager.gameTid() +
                             " (" + m_manager.providerKey() + "): " + result.error);
                m_leftLoading->setText(brls::getStr("page/storeModDetail/loadFailed"));
                m_rightHintLabel->setText(brls::getStr("page/storeModDetail/loadFailed"));
                applyScreenshot(1, {});
                applyScreenshot(2, {});
                auto goBack = [this, token] {
                    CustomDialog::close();
                    brls::sync([this, token] {
                        if (token.stop_requested()) return;
                        Page::popPage(PageAnimType::SlideFromRight);
                    });
                };
                CustomDialog::show(result.error, {{brls::getStr("page/storeModDetail/ok"), goBack}}, goBack);
                return;
            }
            m_manager.setDetail(std::move(result.detail));
            applyLocalState();
            m_leftContent->setVisibility(brls::Visibility::VISIBLE);
            m_leftLoading->setVisibility(brls::Visibility::GONE);
            m_detailLoaded = true;
            auto& d = m_manager.getDetail();
            setActionAvailable(brls::BUTTON_Y, !d.changelog.empty());
            setActionAvailable(brls::BUTTON_X, !d.authorLink.empty() || !d.profileUrl.empty());
            updateDetail();
            loadScreenshots();
            populateFilesPanel();
            inspectFileStructuresAsync();
        });
    }, token);
}

void StoreModDetail::loadScreenshots() {
    const auto& urls = m_manager.getDetail().screenshotUrls;
    for (int i = 1; i <= 2; ++i) {
        size_t idx = static_cast<size_t>(i - 1);
        if (idx < urls.size() && !urls[idx].empty()) {
            loadScreenshot(i, urls[idx]);
        } else {
            applyScreenshot(i, {});
        }
    }
}

void StoreModDetail::loadScreenshot(int index, const std::string& url) {
    auto provider = StoreProviderRegistry::instance().providerByKey(m_manager.providerKey());
    auto token = m_bgStopSource.get_token();

    ThreadPool::instance().submit([this, index, url, provider](std::stop_token token) {
        auto result = provider->fetchScreenshot(url, token);
        if (token.stop_requested()) return;
        imageDecoder::DecodedImage image;
        if (result.success && !result.data.empty()) {
            image = imageDecoder::decodeAuto(result.data.data(), result.data.size(), 512, 360);
        }
        if (token.stop_requested()) return;

        FrameQueue::enqueue(token, [this, index, image = std::move(image)]() mutable {
            applyScreenshot(index, std::move(image));
        });
    }, token);
}

void StoreModDetail::applyScreenshot(int index, imageDecoder::DecodedImage image) {
    brls::Image* screenshots[] = { m_screenshot1, m_screenshot2 };
    SkeletonView* skeletons[] = { m_screenshotSkeleton1, m_screenshotSkeleton2 };
    auto* screenshot = screenshots[index - 1];
    auto* skeleton = skeletons[index - 1];

    int textureId = 0;
    if (image.width > 0 && image.height > 0 && !image.pixels.empty()) {
        textureId = nvgCreateImageRGBA(brls::Application::getNVGContext(), image.width, image.height, 0, image.pixels.data());
    }

    if (textureId > 0) {
        screenshot->innerSetImage(textureId);
        screenshot->setFreeTexture(true);
        screenshot->setFocusable(true);
        screenshot->setShadowType(brls::ShadowType::GENERIC);
    } else {
        screenshot->setImageFromRes("img/mod/noImage.png");
        screenshot->setShadowType(brls::ShadowType::NONE);
    }
    skeleton->setVisibility(brls::Visibility::GONE);
    screenshot->setVisibility(brls::Visibility::VISIBLE);
}

void StoreModDetail::populateFilesPanel() {
    auto& files = m_manager.getDetail().files;
    if (files.empty()) {
        m_rightHintLabel->setText(brls::getStr("page/storeModDetail/noFiles"));
        m_rightHintCard->setVisibility(brls::Visibility::VISIBLE);
        m_fileGrid->setVisibility(brls::Visibility::GONE);
        return;
    }

    m_rightHintCard->setVisibility(brls::Visibility::GONE);
    m_fileGrid->setVisibility(brls::Visibility::VISIBLE);

    autoSelectBestFile();

    auto* ds = new StoreFileListDS(
        files,
        [this] { return m_manager.selectedFileIndex(); },
        [this](size_t idx) { onFileCardClicked(idx); });
    m_fileGrid->setDataSource(ds);
}

void StoreModDetail::autoSelectBestFile() {
    if (m_userSelectedFile) return;
    const auto& files = m_manager.getDetail().files;
    if (files.size() <= 1) return;

    size_t bestIdx = computeBestFileIndex();
    size_t prev = m_manager.selectedFileIndex();
    if (bestIdx != prev) {
        m_manager.setSelectedFileIndex(bestIdx);
        updateDetail();
        if (m_fileGrid && m_fileGrid->getVisibility() == brls::Visibility::VISIBLE) {
            m_fileGrid->reloadItem(prev);
            m_fileGrid->reloadItem(bestIdx);
        }
    }
}

size_t StoreModDetail::computeBestFileIndex() {
    const auto& files = m_manager.getDetail().files;
    if (files.size() <= 1) return 0;

    auto toLow = [](const std::string& s) {
        std::string out = s;
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };

    std::string localVer = format::cleanVersion(m_gameVersion);

    auto scoreFile = [&](const api::mod::StoreFileInfo& f) -> int {
        int score = f.isArchived ? -500 : 0;
        if (f.structureChecked) {
            if (f.compatibility == api::mod::StoreFileCompat::Compatible) score += 1000;
            else if (f.compatibility == api::mod::StoreFileCompat::AutoAdapt) score += 600;
            else if (f.compatibility == api::mod::StoreFileCompat::Unknown) score += 200;
            else score -= 1000;
        }

        std::string fname = toLow(f.fileName);
        std::string desc = toLow(f.description);
        std::string combo = fname + " " + desc;

        if (f.hasPcModManagerPkg ||
            (fname.size() >= 4 && fname.compare(fname.size() - 4, 4, ".bnp") == 0) ||
            (fname.size() >= 5 && fname.compare(fname.size() - 5, 5, ".tkcl") == 0) ||
            combo.find("ukmm") != std::string::npos ||
            combo.find("bcml") != std::string::npos) {
            score -= 1200;
        }

        // Deprioritize overhaul compatibility patches (ROTP, ALOT, Second Wind, Linkle) in favor of Vanilla/Standalone
        if (combo.find("rotp") != std::string::npos ||
            combo.find("relics of the past") != std::string::npos ||
            combo.find("alot") != std::string::npos ||
            combo.find("second wind") != std::string::npos ||
            combo.find("linkle") != std::string::npos) {
            score -= 250;
        }

        // "tkmm" builds are meant to be merged on PC by TotK Mod Manager: they may lack the runtime merge data the
        // plain Switch build ships (e.g. Zonai Fieldworks), so never prefer them for a direct SD install.
        if (fname.find("tkmm") != std::string::npos || desc.find("tkmm only") != std::string::npos) score -= 300;

        // Emulator / PC builds: still usable on console sometimes, so only a soft penalty. A build that explicitly
        // matches the installed game version (+150) can still win over a "switch" build without version info.
        static constexpr const char* kEmuTokens[] = {"emulator", "yuzu", "ryujinx", "suyu", "sudachi", "citron", "recomp"};
        for (const char* tok : kEmuTokens) {
            if (combo.find(tok) != std::string::npos) {
                score -= 100;
                break;
            }
        }

        if (combo.find("vanilla") != std::string::npos) score += 100;
        if (combo.find("standalone") != std::string::npos) score += 80;
        if (combo.find("switch") != std::string::npos) score += 40;

        // Prefer files built for the installed game version (works for any game, not only BotW 1.6/1.9)
        int affinity = archiveExtractor::versionAffinity(f.fileName + " " + f.description, localVer);
        if (affinity > 0) score += 150;
        else if (affinity < 0) score -= 220;

        return score;
    };

    size_t bestIdx = 0;
    int bestScore = scoreFile(files[0]);
    for (size_t i = 1; i < files.size(); ++i) {
        int s = scoreFile(files[i]);
        if (s > bestScore) {
            bestScore = s;
            bestIdx = i;
        }
    }
    return bestIdx;
}

void StoreModDetail::showFilePicker() {
    auto& files = m_manager.getDetail().files;
    if (files.empty()) return;

    std::string localVer = format::cleanVersion(m_gameVersion);
    size_t best = computeBestFileIndex();

    ContextMenuPage picker(brls::getStr("page/storeModDetail/chooseFileTitle"));
    picker.setIcon(format::themedIconPath("img/mod/download"));

    for (size_t i = 0; i < files.size(); ++i) {
        const auto& f = files[i];
        std::string title = f.fileName.empty() ? ("#" + std::to_string(i + 1)) : f.fileName;

        std::vector<std::string> parts;
        if (i == best) parts.push_back("★ " + brls::getStr("page/storeModDetail/chooseFileRecommended"));
        if (f.fileSize > 0) parts.push_back(format::fileSize(f.fileSize));
        if (!f.dateAdded.empty()) parts.push_back(format::timeAgo(f.dateAdded));
        int affinity = archiveExtractor::versionAffinity(f.fileName + " " + f.description, localVer);
        if (affinity > 0) parts.push_back(brls::getStr("page/storeModDetail/fileVersionMatch"));
        else if (affinity < 0) parts.push_back(brls::getStr("page/storeModDetail/fileVersionOther"));
        if (f.structureChecked) {
            if (f.compatibility == api::mod::StoreFileCompat::Compatible) parts.push_back(brls::getStr("page/storeModDetail/compatSwitchReady"));
            else if (f.compatibility == api::mod::StoreFileCompat::AutoAdapt) parts.push_back(brls::getStr("page/storeModDetail/compatSwitchAuto"));
            else if (f.compatibility == api::mod::StoreFileCompat::Incompatible) parts.push_back("[!] " + brls::getStr(f.hasPcModManagerPkg
                ? "page/storeModDetail/compatIncompatiblePcManager"
                : (f.hasPcFiles ? "page/storeModDetail/compatIncompatiblePc" : "page/storeModDetail/compatIncompatible")));
        }
        std::string hint;
        for (const auto& p : parts) {
            if (!hint.empty()) hint += "  ·  ";
            hint += p;
        }
        if (!f.description.empty()) {
            std::string desc = format::truncateUtf8(f.description, 90);
            for (char& c : desc) {
                if (c == '\n' || c == '\r') c = ' ';
            }
            hint += hint.empty() ? desc : "\n" + desc;
        }

        auto& item = picker.addAction(title, hint);
        if (i == m_manager.selectedFileIndex()) item.setBadge("");
        item.onSelected([this, i] {
            auto& liveFiles = m_manager.getDetail().files;
            if (i >= liveFiles.size()) return;
            m_userSelectedFile = true;
            size_t prev = m_manager.selectedFileIndex();
            m_manager.setSelectedFileIndex(i);
            if (prev != i) {
                m_fileGrid->reloadItem(prev);
                m_fileGrid->reloadItem(i);
                updateDetail();
            }
            showDownloadConfirmDialog();
        });
    }
    picker.show();
}

void StoreModDetail::inspectFileStructuresAsync() {
    auto& files = m_manager.getDetail().files;
    if (files.empty()) return;

    auto provider = StoreProviderRegistry::instance().providerByKey(m_manager.providerKey());
    auto token = m_bgStopSource.get_token();
    // Cap the inspected files to stay light on network/RAM (they run one after another in the background)
    size_t count = std::min<size_t>(files.size(), 12);
    std::vector<api::mod::StoreFileInfo> snapshot(files.begin(), files.begin() + static_cast<ptrdiff_t>(count));
    std::string tidHint = m_manager.gameTid();
    for (auto& s : snapshot) {
        if (s.gameTidHint.empty()) s.gameTidHint = tidHint;
    }

    ThreadPool::instance().submit([this, snapshot = std::move(snapshot), provider](std::stop_token token) mutable {
        for (size_t i = 0; i < snapshot.size(); ++i) {
            if (token.stop_requested()) return;
            if (snapshot[i].structureChecked) continue;
            provider->inspectFileStructure(snapshot[i], token);
            if (token.stop_requested()) return;

            auto inspected = snapshot[i];
            brls::sync([this, i, inspected = std::move(inspected), token]() mutable {
                if (token.stop_requested()) return;
                auto& liveFiles = m_manager.getDetail().files;
                if (i >= liveFiles.size()) return;
                liveFiles[i] = std::move(inspected);
                m_fileGrid->reloadItem(i);
                autoSelectBestFile();
            });
        }
    }, token);
}

void StoreModDetail::updateScrollHintVisibility() {
    bool contentOverflows = m_scrollContent->getHeight() > m_scroll->getHeight();
    auto visibility = m_detailLoaded && !m_leftCard->isFocused() && contentOverflows ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE;
    if (m_scrollHint->getVisibility() != visibility) m_scrollHint->setVisibility(visibility);
}

void StoreModDetail::updateDetail() {
    auto& detail = m_manager.getDetail();

    m_modIcon->setImageFromRes(modTypeIcon(detail.modType));
    m_modName->setText(detail.modName);
    m_installedIcon->setVisibility(detail.downloaded ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
    m_installedUpdateBadge->setVisibility(detail.downloaded && detail.hasUpdate ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
    m_buttonDownload->setBadgeVisible(detail.downloaded && detail.hasUpdate);

    m_statLike->setText(std::to_string(detail.likeCount));
    m_statDownload->setText(std::to_string(detail.downloadCount));
    m_statTime->setText(format::timeAgo(detail.uploadTime));

    std::string typeLabel = !detail.categoryName.empty() ? detail.categoryName : modTypeText(detail.modType);
    m_tagType->setText(typeLabel);
    m_tagAuthor->setText(detail.author.empty() ? brls::getStr("page/storeModDetail/unknownAuthor") : brls::getStr("page/storeModDetail/authorPrefix", detail.author));

    int64_t displaySize = detail.fileSize;
    if (m_manager.selectedFileIndex() < detail.files.size() && detail.files[m_manager.selectedFileIndex()].fileSize > 0) {
        displaySize = detail.files[m_manager.selectedFileIndex()].fileSize;
    }
    m_tagSize->setText(displaySize > 0 ? format::fileSize(displaySize) : brls::getStr("page/storeModDetail/sizeUnknown"));
    m_tagVersion->setText(detail.modVersion.empty() ? brls::getStr("page/storeModDetail/modVersionUnknown") : brls::getStr("page/storeModDetail/modVersionFmt", format::cleanVersion(detail.modVersion)));

    if (detail.gameVersion.empty()) m_tagGameVersion->setText(brls::getStr("page/storeModDetail/gameVersionUnknown"));
    else if (detail.gameVersion == "0") m_tagGameVersion->setText(brls::getStr("page/storeModDetail/gameVersionUniversal"));
    else m_tagGameVersion->setText(brls::getStr("page/storeModDetail/gameVersionFmt", format::cleanVersion(detail.gameVersion)));

    std::string desc = detail.description.empty() ? brls::getStr("page/storeModDetail/noDescription") : detail.description;
    if (detail.filesBehindUpdate) desc = filesBehindUpdateNote(detail) + "\n\n" + desc;
    m_descBody->setText(desc);

    updateScrollHintVisibility();
}

void StoreModDetail::applyLocalState() {
    auto& detail = m_manager.getDetail();
    detail.downloaded = false;
    detail.hasUpdate = false;
    detail.installed = false;

    if (!m_localModManager || detail.modId <= 0) return;

    int idx = m_localModManager->findByModID(detail.modId);
    if (idx < 0) return;

    detail.downloaded = true;

    auto& localMod = m_localModManager->mods()[idx];
    detail.installed = localMod.isInstalled;
    detail.hasUpdate = api::mod::isOutdated(detail, localMod.fileCrc32);
}

void StoreModDetail::showChangelogDialog() {
    auto& changelog = m_manager.getDetail().changelog;
    std::string text = changelog.empty() ? brls::getStr("page/storeModDetail/noChangelog") : changelog;

    auto* body = new brls::Box();
    body->setAxis(brls::Axis::COLUMN);
    body->setWidthPercentage(100);

    auto* label = new brls::Label();
    label->setText(text);
    label->setFontSize(20);
    label->setLineHeight(1.35f);
    label->setHorizontalAlign(brls::HorizontalAlign::LEFT);
    label->setSingleLine(false);
    label->setWidthPercentage(100);
    body->addView(label);

    ScrollDialog::show(body, brls::getStr("page/storeModDetail/cancel"), [] { ScrollDialog::close(); }, brls::getStr("page/storeModDetail/confirm"), [] { ScrollDialog::close(); });
}

void StoreModDetail::onFileCardClicked(size_t fileIndex) {
    auto& files = m_manager.getDetail().files;
    if (fileIndex >= files.size()) return;
    m_userSelectedFile = true;
    size_t prev = m_manager.selectedFileIndex();
    m_manager.setSelectedFileIndex(fileIndex);
    if (prev != fileIndex) {
        m_fileGrid->reloadItem(prev);
        m_fileGrid->reloadItem(fileIndex);
        updateDetail();
    }
    // The user already picked this exact file card: go straight to the confirmation
    onDownloadAction(true);
}

void StoreModDetail::onDownloadAction(bool fileAlreadyChosen) {
    if (m_downloading.load(std::memory_order_acquire)) return;
    auto& detail = m_manager.getDetail();
    if (detail.files.empty()) {
        CustomDialog::show(brls::getStr("page/storeModDetail/noFiles"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
        return;
    }

    if (showDownloadedPrompt(detail, fileAlreadyChosen)) return;
    // Several downloads (e.g. "for 1.6" / "for 1.9", Vanilla / ROTP): let the user choose instead of
    // silently using the auto-selected file. The recommended one is marked in the list.
    if (!fileAlreadyChosen && detail.files.size() > 1) {
        showFilePicker();
        return;
    }
    showDownloadConfirmDialog();
}

bool StoreModDetail::showDownloadedPrompt(const api::mod::ModDetail& detail, bool fileAlreadyChosen) {
    if (!detail.downloaded) return false;

    if (!detail.hasUpdate) CustomDialog::show(brls::getStr("page/storeModDetail/noRepeatInstall"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
    else if (detail.installed) CustomDialog::show(brls::getStr("page/storeModDetail/updateInstalledBlocked"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
    else CustomDialog::show(brls::getStr("page/storeModDetail/confirmUpdate"), {{brls::getStr("page/storeModDetail/cancel"), [] { CustomDialog::close(); }}, {brls::getStr("page/storeModDetail/confirm"), [this, fileAlreadyChosen] {
        CustomDialog::close([this, fileAlreadyChosen] {
            // Mods with one file per game version: updating must not silently switch to another variant
            if (!fileAlreadyChosen && m_manager.getDetail().files.size() > 1) showFilePicker();
            else startDownload(true);
        });
    }}});

    return true;
}

namespace {

/** @brief Sources whose patches only match one build of the game (the version comes from the repository path) */
bool isVersionedPatch(const api::mod::ModDetail& detail) {
    return detail.providerKey == "github_theboy181" || detail.providerKey == "github_kenjinx" ||
           detail.providerKey == "github_stevensnd" || detail.providerKey == "github_stevensnd_ue";
}

std::string wrongVersionNote(const std::string& patchVersions, const std::string& gameVersion) {
    return "[!] " + brls::getStr("page/storeModDetail/patchWrongVersion", patchVersions, format::cleanVersion(gameVersion));
}

/** @brief Every .pchtxt inside a downloaded mod, still zipped or already extracted */
std::vector<std::string> listPchtxt(const std::string& stagedPath, bool isZip) {
    std::vector<std::string> out;
    auto add = [&](const std::string& path) {
        if (path.size() > 7 && strcasecmp(path.c_str() + path.size() - 7, ".pchtxt") == 0) out.push_back(path);
    };
    if (isZip) {
        ZipReader zip(stagedPath);
        if (zip.isOpen()) for (const auto& entry : zip.files()) add(entry.path);
        return out;
    }
    std::vector<std::string> dirs = {stagedPath};
    while (!dirs.empty()) {
        std::string dir = std::move(dirs.back());
        dirs.pop_back();
        for (const auto& e : fs::listItems(dir)) {
            if (e.isFile) add(dir + "/" + e.name);
            else if (e.name != "romfs") dirs.push_back(dir + "/" + e.name); // can hold thousands of files, never a pchtxt
        }
    }
    return out;
}

} // namespace

void StoreModDetail::showDownloadConfirmDialog() {
    auto& detail = m_manager.getDetail();
    size_t idx = std::min(m_manager.selectedFileIndex(), detail.files.size() - 1);
    const auto& file = detail.files[idx];

    std::string prompt;
    if (file.structureChecked && file.compatibility == api::mod::StoreFileCompat::Incompatible) {
        prompt = brls::getStr(file.hasPcModManagerPkg
            ? "page/storeModDetail/pcManagerDownloadWarn"
            : "page/storeModDetail/incompatibleDownloadWarn");
    } else {
        prompt = brls::getStr("page/storeModDetail/confirmDownload");
    }
    if (!file.fileName.empty()) {
        prompt += "\n\n" + file.fileName;
        if (file.fileSize > 0) prompt += " (" + format::fileSize(file.fileSize) + ")";
        if (file.structureChecked) {
            if (file.compatibility == api::mod::StoreFileCompat::Compatible) {
                prompt += "\n[OK] " + brls::getStr("page/storeModDetail/compatSwitchReady");
                if (!file.compatibilitySummary.empty()) prompt += " " + file.compatibilitySummary;
            } else if (file.compatibility == api::mod::StoreFileCompat::AutoAdapt) {
                prompt += "\n[AUTO] " + brls::getStr("page/storeModDetail/compatSwitchAuto");
                if (!file.compatibilitySummary.empty()) prompt += " " + file.compatibilitySummary;
            } else if (file.compatibility == api::mod::StoreFileCompat::Incompatible) {
                prompt += "\n[!] " + brls::getStr(file.hasPcModManagerPkg
                    ? "page/storeModDetail/compatIncompatiblePcManager"
                    : (file.hasPcFiles
                        ? "page/storeModDetail/compatIncompatiblePc"
                        : "page/storeModDetail/compatIncompatible"));
                if (!file.compatibilitySummary.empty()) prompt += " " + file.compatibilitySummary;
            }
        }
        if (file.hasLooseUiIcons) {
            prompt += "\n" + brls::getStr("page/storeModDetail/compatLooseUiIcons");
        }
    }
    if (detail.filesBehindUpdate) prompt += "\n\n" + filesBehindUpdateNote(detail);
    if (isVersionedPatch(detail) && patchVersionDiffers(detail.gameVersion, m_gameVersion)) {
        prompt += "\n\n" + wrongVersionNote(format::cleanVersion(detail.gameVersion), m_gameVersion);
    }

    CustomDialog::show(prompt, {
        {brls::getStr("page/storeModDetail/cancel"), [] { CustomDialog::close(); }},
        {brls::getStr("page/storeModDetail/confirm"), [this] {
            CustomDialog::close([this] {
                const auto& d = m_manager.getDetail();
                startDownload(d.downloaded && d.hasUpdate);
            });
        }},
    });
}

namespace {

/**
 * @brief Called on the download worker: shows the variant picker on the UI thread and blocks until the
 *        user picks an option (returns its index) or backs out / cancels (returns -1).
 */
int waitForVariantPick(const archiveExtractor::VariantChoice& variants, std::stop_token token) {
    struct PickState {
        std::mutex m;
        std::condition_variable cv;
        int choice = -2; // -2 = pending, -1 = cancelled
        void set(int v) {
            {
                std::lock_guard lock(m);
                if (choice != -2) return;
                choice = v;
            }
            cv.notify_all();
        }
    };
    auto state = std::make_shared<PickState>();

    brls::sync([variants, state, token] {
        if (token.stop_requested()) {
            state->set(-1);
            return;
        }
        ContextMenuPage picker(brls::getStr("page/storeModDetail/chooseVariantTitle"));
        picker.setIcon(format::themedIconPath("img/mod/download"));
        for (size_t i = 0; i < variants.options.size(); ++i) {
            const auto& o = variants.options[i];
            std::string hint = brls::getStr("page/storeModDetail/variantFiles", std::to_string(o.fileCount));
            if (o.recommended) {
                hint = "★ " + brls::getStr("page/storeModDetail/chooseFileRecommended") + "  ·  " + hint;
            }
            auto& item = picker.addAction(o.label, hint);
            item.onSelected([state, i] { state->set(static_cast<int>(i)); });
        }
        // The menu calls onDismiss BEFORE the chosen item's listener, so defer the "cancel" by one frame;
        // a real selection made in the same close cycle wins.
        picker.setOnDismiss([state] {
            brls::sync([state] { state->set(-1); });
        });
        picker.show();
    });

    std::unique_lock lock(state->m);
    while (state->choice == -2) {
        if (token.stop_requested()) return -1;
        state->cv.wait_for(lock, std::chrono::milliseconds(250));
    }
    return state->choice;
}

} // namespace

void StoreModDetail::startDownload(bool updateMode) {
    bool expected = false;
    if (!m_downloading.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;

    auto& detail = m_manager.getDetail();
    if (detail.files.empty()) {
        m_downloading.store(false, std::memory_order_release);
        return;
    }

    size_t fileIdx = std::min(m_manager.selectedFileIndex(), detail.files.size() - 1);
    api::mod::StoreFileInfo targetFile = detail.files[fileIdx];
    appLog::info("StoreModDetail", "Downloading '" + detail.modName + "' file #" + std::to_string(fileIdx + 1) + "/" +
                                       std::to_string(detail.files.size()) + ": " + targetFile.fileName +
                                       (targetFile.fileId.empty() ? "" : " (id " + targetFile.fileId + ")") +
                                       (m_userSelectedFile ? " [user pick]" : " [auto]"));

    // Cancel background screenshot & compatibility probes immediately to free workers, sockets, and Wi-Fi for the download
    m_bgStopSource.request_stop();
    m_downloadStop = std::stop_source{};
    auto dlToken = m_downloadStop.get_token();

    auto onCancel = [this] {
        m_downloadStop.request_stop();
        m_downloading.store(false, std::memory_order_release);
        ProgressDialog::close();
    };

    detail.downloadCount++;
    m_statDownload->setText(std::to_string(detail.downloadCount));

    ProgressDialog::show(brls::getStr("page/storeModDetail/downloading", detail.modName), {{brls::getStr("page/storeModDetail/cancel"), onCancel}}, onCancel);
    ProgressDialog::setLeftText(brls::getStr("page/storeModDetail/calculating"));
    ProgressDialog::setRightText("--:--");

    int modId = detail.modId;
    int64_t expectedFileSize = targetFile.fileSize > 0 ? targetFile.fileSize : detail.fileSize;
    std::string gameTid = detail.gameTid.empty() ? m_manager.gameTid() : detail.gameTid;
    for (char& c : gameTid) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string gameNameEn = detail.gameNameEn.empty() ? m_gameName : detail.gameNameEn;
    std::string gameName = detail.gameName.empty() ? m_gameName : detail.gameName;
    std::string modName = detail.modName;
    std::string gameVersion = format::cleanVersion(m_gameVersion);
    auto provider = StoreProviderRegistry::instance().providerByKey(m_manager.providerKey());

    ThreadPool::instance().submit([this, updateMode, modId, targetFile = std::move(targetFile), expectedFileSize, gameTid, gameNameEn, gameName, modName, gameVersion, provider](std::stop_token token) {
        struct DownloadFlagGuard {
            std::atomic<bool>* flag;
            std::stop_token tk;
            ~DownloadFlagGuard() {
                if (!tk.stop_requested() && flag) flag->store(false, std::memory_order_release);
            }
        } flagGuard{&m_downloading, token};
        std::string modDirName = textClean::sanitizeFat32Name(modName, 64, false, false);
        if (modDirName.empty()) modDirName = "mod_" + std::to_string(modId);

        std::string ext = targetFile.isRawCheatTxt ? ".txt"
                        : targetFile.isRawPchtxt   ? ".pchtxt"
                        : targetFile.isRawIps      ? ".ips"
                                                   : ".zip";
        if (!targetFile.isRawCheatTxt && !targetFile.isCheatPack && !targetFile.isRawPchtxt && !targetFile.isRawIps && targetFile.multiPartUrls.size() <= 1) {
            auto dot = targetFile.fileName.rfind('.');
            if (dot != std::string::npos) {
                ext = targetFile.fileName.substr(dot);
                for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
        std::string tempDir = std::string(config::modShopDir) + "temp/";
        fs::ensureDir(tempDir);
        std::string uniqueStem = modDirName + "_" + std::to_string(modId);
        std::string tempPath = tempDir + uniqueStem + ext;
        std::string extractDir = tempDir + uniqueStem + "_stage";
        fs::deleteFile(tempPath);
        fs::removeDirAll(extractDir);

        using Clock = std::chrono::steady_clock;
        auto lastProgressTime = Clock::now();
        auto lastBarTime = Clock::now();
        auto lastTextTime = Clock::now();
        long long lastBytes = 0;
        double smoothedSpeed = 0;

        auto onProgress = [&, token](size_t total, size_t now) -> bool {
            auto t = Clock::now();
            if (static_cast<long long>(now) < lastBytes) {
                lastBytes = 0;
                smoothedSpeed = 0;
                lastProgressTime = t;
            }
            bool firstBytes = (now > 0 && lastBytes == 0);
            bool textUpdate = firstBytes || std::chrono::duration<double>(t - lastTextTime).count() >= 0.75;
            bool barUpdate = firstBytes || std::chrono::duration<double>(t - lastBarTime).count() >= 0.1;
            size_t effectiveTotal = total > 0 ? total : static_cast<size_t>(expectedFileSize > 0 ? expectedFileSize : 0);
            float pct = effectiveTotal > 0 ? now * 100.0f / effectiveTotal : 0.0f;

            if (textUpdate) {
                double dt = std::chrono::duration<double>(t - lastProgressTime).count();
                double instant = dt > 0.01 ? (static_cast<double>(now) - static_cast<double>(lastBytes)) / dt : 0;
                if (instant < 0) instant = 0;
                constexpr double alpha = 0.3;
                smoothedSpeed = (smoothedSpeed < 1.0) ? instant : alpha * instant + (1.0 - alpha) * smoothedSpeed;
                lastBytes = static_cast<long long>(now);
                lastProgressTime = t;
            }

            if (textUpdate || barUpdate) {
                double speed = smoothedSpeed;
                long long remaining = effectiveTotal > now ? static_cast<long long>(effectiveTotal - now) : 0;
                int etaSeconds = speed > 0 ? static_cast<int>(remaining / speed) : 0;
                size_t nowCopy = now;
                size_t totalCopy = effectiveTotal;

                brls::sync([=] {
                    if (token.stop_requested()) return;
                    if (barUpdate) ProgressDialog::setMainProgress(pct);
                    if (textUpdate) {
                        std::string left = format::transferSpeed(speed) + "  " + format::fileSize(nowCopy);
                        if (totalCopy > 0) left += " / " + format::fileSize(totalCopy);
                        ProgressDialog::setLeftText(left);
                        ProgressDialog::setRightText(format::duration(etaSeconds, "HH:MM:SS"));
                    }
                });

                if (textUpdate) lastTextTime = t;
                if (barUpdate) lastBarTime = t;
            }
            return true;
        };

        std::vector<std::string> multiPartPaths;
        api::ApiResult result;
        deviceControl::CpuBoost::enableFastLoad();
        if (targetFile.multiPartUrls.size() > 1) {
            size_t completedBytes = 0;
            size_t grandTotal = expectedFileSize > 0 ? static_cast<size_t>(expectedFileSize) : 0;
            result.success = true;
            for (size_t i = 0; i < targetFile.multiPartUrls.size(); ++i) {
                if (token.stop_requested()) {
                    result.success = false;
                    break;
                }
                char partSuffix[32];
                std::snprintf(partSuffix, sizeof(partSuffix), ".part%02zu.rar", i + 1);
                std::string partPath = tempDir + uniqueStem + partSuffix;
                fs::deleteFile(partPath);
                multiPartPaths.push_back(partPath);

                api::mod::StoreFileInfo partFile = targetFile;
                partFile.downloadUrl = targetFile.multiPartUrls[i];
                partFile.multiPartUrls.clear();

                auto partProgress = [&](size_t partTotal, size_t partNow) -> bool {
                    size_t effTotal = grandTotal > 0 ? grandTotal : (completedBytes + partTotal);
                    return onProgress(effTotal, completedBytes + partNow);
                };
                auto partRes = provider->downloadModFile(partFile, partPath, partProgress, token);
                if (token.stop_requested() || !partRes.success) {
                    result = std::move(partRes);
                    break;
                }
                int64_t sz = fs::getFileSize(partPath);
                if (sz > 0) completedBytes += static_cast<size_t>(sz);
            }
        } else if (targetFile.isCheatPack) {
            std::string cheatDir = extractDir + "/contents/" + gameTid + "/cheats";
            result = provider->downloadModFile(targetFile, cheatDir, onProgress, token);
        } else {
            result = provider->downloadModFile(targetFile, tempPath, onProgress, token);
        }
        deviceControl::CpuBoost::disable();

        auto cleanupMultiParts = [&] {
            for (const auto& p : multiPartPaths) fs::deleteFile(p);
        };

        if (token.stop_requested() || !result.success) {
            fs::deleteFile(tempPath);
            cleanupMultiParts();
            fs::removeDirAll(extractDir);
            if (token.stop_requested()) return;
            brls::sync([error = std::move(result.error), token] {
                if (token.stop_requested()) return;
                CustomDialog::show(error, {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
            });
            return;
        }

        std::string stagedPath = tempPath;
        bool isZip = false;

        if (targetFile.isCheatPack) {
            stagedPath = extractDir;
            isZip = false;
        } else if (targetFile.isRawCheatTxt) {
            // Package raw Atmosphere cheat .txt into contents/<TID>/cheats/<BUILD_ID>.txt (uppercase 16-hex stem)
            std::string cheatName = textClean::sanitizeFat32Name(targetFile.fileName, 64, false, true);
            if (cheatName.empty() || cheatName.size() < 4 || cheatName.compare(cheatName.size() - 4, 4, ".txt") != 0) {
                cheatName = (targetFile.buildId.empty() ? "cheat" : targetFile.buildId) + ".txt";
            }
            if (cheatName.size() > 4) {
                for (size_t k = 0; k + 4 < cheatName.size(); ++k) {
                    cheatName[k] = static_cast<char>(std::toupper(static_cast<unsigned char>(cheatName[k])));
                }
                for (size_t k = cheatName.size() - 4; k < cheatName.size(); ++k) {
                    cheatName[k] = static_cast<char>(std::tolower(static_cast<unsigned char>(cheatName[k])));
                }
            }
            std::string cheatDir = extractDir + "/contents/" + gameTid + "/cheats";
            if (!fs::ensureDir(cheatDir) || !fs::moveFile(tempPath, cheatDir + "/" + cheatName)) {
                fs::deleteFile(tempPath);
                fs::removeDirAll(extractDir);
                brls::sync([token] {
                    if (token.stop_requested()) return;
                    CustomDialog::show(brls::getStr("other/installer/zipExtractFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
                });
                return;
            }
            stagedPath = extractDir;
            isZip = false;
        } else if (targetFile.isRawPchtxt) {
            // Stage raw .pchtxt patch directly in extractDir (ModInstaller auto-converts to IPS32)
            std::string pchName = textClean::sanitizeFat32Name(targetFile.fileName, 64, false, true);
            if (pchName.empty() || pchName.size() < 7) pchName = "patch.pchtxt";
            if (!fs::ensureDir(extractDir) || !fs::moveFile(tempPath, extractDir + "/" + pchName)) {
                fs::deleteFile(tempPath);
                fs::removeDirAll(extractDir);
                brls::sync([token] {
                    if (token.stop_requested()) return;
                    CustomDialog::show(brls::getStr("other/installer/zipExtractFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
                });
                return;
            }
            stagedPath = extractDir;
            isZip = false;
        } else if (targetFile.isRawIps) {
            // Stage raw .ips patch into exefs_patches/<modDirName>/<file>.ips
            std::string ipsName = textClean::sanitizeFat32Name(targetFile.fileName, 64, false, true);
            if (ipsName.empty() || ipsName.size() < 4) ipsName = "patch.ips";
            std::string ipsDir = extractDir + "/exefs_patches/" + modDirName;
            if (!fs::ensureDir(ipsDir) || !fs::moveFile(tempPath, ipsDir + "/" + ipsName)) {
                fs::deleteFile(tempPath);
                fs::removeDirAll(extractDir);
                brls::sync([token] {
                    if (token.stop_requested()) return;
                    CustomDialog::show(brls::getStr("other/installer/zipExtractFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
                });
                return;
            }
            stagedPath = extractDir;
            isZip = false;
        } else if (multiPartPaths.empty() && ext == ".zip" && archiveExtractor::isZipReadyForDirectInstall(tempPath, gameTid)) {
            // Standard miniz-compatible ZIP with recognized mod layout: zero extra SD copy
            stagedPath = tempPath;
            isZip = true;
        } else {
            // Universal streaming libarchive extraction (.rar, multi-volume .rar, .7z, .tar.*, non-standard .zip)
            brls::sync([modName, token] {
                if (token.stop_requested()) return;
                ProgressDialog::setTitle(brls::getStr("page/storeModDetail/extracting", modName));
                ProgressDialog::setMainProgress(0.0f);
                ProgressDialog::setLeftText("");
                ProgressDialog::setRightText("");
            });

            auto lastExtractUi = Clock::now();
            auto onExtractProgress = [&, token](float pct, int filesDone, const std::string& entryName) {
                auto now = Clock::now();
                if (pct < 100.0f && std::chrono::duration<double>(now - lastExtractUi).count() < 0.12) return;
                lastExtractUi = now;

                brls::sync([pct, filesDone, entryName, token] {
                    if (token.stop_requested()) return;
                    ProgressDialog::setMainProgress(pct);
                    ProgressDialog::setLeftText(entryName);
                    ProgressDialog::setRightText(std::to_string(filesDone));
                });
            };

            deviceControl::CpuBoost::enableFastLoad();
            auto extractRes = !multiPartPaths.empty()
                ? archiveExtractor::extractMultiVolumeToDir(multiPartPaths, extractDir, onExtractProgress, token)
                : archiveExtractor::extractToDir(tempPath, extractDir, onExtractProgress, token);
            deviceControl::CpuBoost::disable();
            fs::deleteFile(tempPath);
            cleanupMultiParts();

            if (token.stop_requested() || extractRes.cancelled) {
                fs::removeDirAll(extractDir);
                return;
            }
            if (!extractRes.success) {
                appLog::error("StoreModDetail", "Extraction failed for " + modName + ": " + extractRes.error);
                fs::removeDirAll(extractDir);
                brls::sync([error = std::move(extractRes.error), token] {
                    if (token.stop_requested()) return;
                    CustomDialog::show(error, {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
                });
                return;
            }

            // Archives bundling mutually exclusive versions ("For 1.6.0/", "For 1.9.0/", "Normal/" vs
            // "Name Change/"): ask the user which one to keep instead of guessing silently.
            archiveExtractor::expandNestedArchives(extractDir, token);
            archiveExtractor::VariantChoice variants;
            if (archiveExtractor::findVariantChoice(extractDir, gameTid, gameVersion, variants)) {
                int picked = waitForVariantPick(variants, token);
                if (token.stop_requested() || picked < 0) {
                    fs::removeDirAll(extractDir);
                    if (!token.stop_requested()) {
                        brls::sync([token] {
                            if (token.stop_requested()) return;
                            ProgressDialog::close();
                        });
                    }
                    return;
                }
                archiveExtractor::applyVariantChoice(extractDir, gameTid, variants, static_cast<size_t>(picked));
                appLog::info("StoreModDetail", "Variant chosen for " + modName + ": " + variants.options[static_cast<size_t>(picked)].label);
            }

            archiveExtractor::normalizeExtractedModDir(extractDir, gameTid, modDirName, gameVersion);
            appLog::info("StoreModDetail", "Extracted & normalized " + modName + " (" + gameTid + ")");
            stagedPath = extractDir;
            isZip = false;
        }

        std::string note;
        std::string otherVersions = patchVersionsWithoutGame(listPchtxt(stagedPath, isZip), gameVersion);
        if (!otherVersions.empty()) {
            appLog::warn("StoreModDetail", modName + " only has patches for game version(s) " + otherVersions + ", installed: " + gameVersion);
            note = "\n\n" + wrongVersionNote(otherVersions, gameVersion);
        }

        brls::sync([this, updateMode, gameTid, gameNameEn, gameName, modDirName, stagedPath, isZip, modName, note, token] {
            if (token.stop_requested()) {
                if (isZip) fs::deleteFile(stagedPath);
                else fs::removeDirAll(stagedPath);
                return;
            }
            if (updateMode) finishUpdateOnMainThread(stagedPath, isZip, modName, note);
            else finishDownloadOnMainThread(gameTid, gameNameEn, gameName, modDirName, stagedPath, isZip, modName, note);
        });
    }, dlToken);
}

void StoreModDetail::finishDownloadOnMainThread(const std::string& gameTid, const std::string& gameNameEn, const std::string& gameName, const std::string& modDirName, const std::string& stagedPath, bool isZip, const std::string& modName, const std::string& note) {
    ProgressDialog::hideButtons();

    std::string gameDir;
    bool saved = false;
    if (m_localModManager) {
        gameDir = m_localModManager->game().dirPath;
        ModInfo modInfo;
        saved = m_manager.createDownloadedMod(gameDir, modDirName, stagedPath, isZip, modInfo);
        if (saved) m_gameManager.addExistingGameFromStore(gameDir);
        if (saved) m_localModManager->setPendingFocus(modInfo.modID);
        if (saved) m_localModManager->addModFromStore(std::move(modInfo));
    } else {
        gameDir = m_gameManager.addNewGameFromStore(gameTid, gameNameEn, gameName);
        saved = m_manager.saveDownloadedMod(gameDir, modDirName, stagedPath, isZip);
    }

    int gameIndex = m_gameManager.findByDirPath(gameDir);
    if (!saved) {
        appLog::error("StoreModDetail", "Could not move the downloaded mod into " + gameDir + ": " + modName);
        if (!m_localModManager && gameIndex >= 0) {
            int left = fs::countDirs(gameDir);
            if (left > 0) m_gameManager.setModCount(gameIndex, left);
            else m_gameManager.setPendingCleanup(gameDir); // the game entry was created just for this mod
        }
        CustomDialog::show(brls::getStr("other/api/saveFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
        return;
    }
    if (gameIndex >= 0) loadGameMetadata(gameIndex, gameTid);
    m_gameManager.setPendingFocusPath(gameDir);
    m_installedIcon->setVisibility(brls::Visibility::VISIBLE);
    appLog::info("StoreModDetail", "Download complete: " + modName + " -> " + gameDir);
    showCompleteDialog(brls::getStr("page/storeModDetail/downloadComplete", modName) + note);
}

void StoreModDetail::loadGameMetadata(int gameIndex, const std::string& gameTid) {
    auto& game = m_gameManager.games()[gameIndex];
    if (game.iconId > 0) return;

    auto meta = m_gameManager.fetchMetadata(gameIndex);
    if (meta.name.empty()) return;

    m_gameManager.setGameName(gameIndex, meta.name);
    m_gameManager.setVersion(gameIndex, meta.version);

    auto& tc = brls::TextureCache::instance();
    int iconId = tc.getCache(gameTid);
    if (iconId == 0 && !meta.icon.empty()) {
        auto* vg = brls::Application::getNVGContext();
        iconId = nvgCreateImageMem(vg, 0, const_cast<unsigned char*>(meta.icon.data()), static_cast<int>(meta.icon.size()));
        if (iconId > 0) tc.addCache(gameTid, iconId);
    }
    if (iconId > 0) game.iconId = iconId;
}

void StoreModDetail::finishUpdateOnMainThread(const std::string& stagedPath, bool isZip, const std::string& modName, const std::string& note) {
    ProgressDialog::hideButtons();

    auto& detail = m_manager.getDetail();
    int index = m_localModManager->findByModID(detail.modId);
    if (index < 0) {
        if (isZip) fs::deleteFile(stagedPath);
        else fs::removeDirAll(stagedPath);
        CustomDialog::show(brls::getStr("page/storeModDetail/updateFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
        return;
    }

    auto& oldMod = m_localModManager->mods()[index];
    ModInfo modInfo = m_manager.buildDownloadedModInfo(oldMod.dirName, oldMod.path, isZip);
    if (!m_localModManager->updateModFromStore(index, std::move(modInfo), stagedPath, isZip)) {
        if (isZip) fs::deleteFile(stagedPath);
        else fs::removeDirAll(stagedPath);
        CustomDialog::show(brls::getStr("page/storeModDetail/updateFailed"), {{brls::getStr("page/storeModDetail/ok"), [] { CustomDialog::close(); }}});
        return;
    }

    m_gameManager.setPendingFocusPath(m_localModManager->game().dirPath);
    m_localModManager->setPendingFocus(detail.modId);
    applyLocalState();
    updateDetail();

    showCompleteDialog(brls::getStr("page/storeModDetail/updateComplete", modName) + note);
}

void StoreModDetail::showCompleteDialog(const std::string& message) {
    bool fromModList = m_fromModList;
    std::string backKey = fromModList ? "page/storeModDetail/backToModList" : "page/storeModDetail/backToHome";
    CustomDialog::show(message, {
        {brls::getStr("page/storeModDetail/continueBrowse"), [] { CustomDialog::close(); }},
        {brls::getStr(backKey), [this, fromModList] {
            auto* pageHost = dynamic_cast<PageHost*>(getParent());
            if (!pageHost) { CustomDialog::close(); return; }
            int popCount = static_cast<int>(pageHost->getPageCount()) - (fromModList ? 2 : 1);
            CustomDialog::close([this, popCount] { popFromDetail(popCount); });
        }},
    });
}
