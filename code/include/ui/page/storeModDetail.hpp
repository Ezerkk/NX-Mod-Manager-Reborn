/**
 * StoreModDetail - Online store mod/cheat detail page (IModStoreProvider-backed)
 *
 * Left card (mod info + description) + Middle card (max 2 RAM-safe screenshots + download)
 * + Right card (downloadable files + pre-download structure compatibility inspection).
 */

#pragma once

#include "core/gameManager.hpp"
#include "core/modManager.hpp"
#include "core/storeModDetailManager.hpp"
#include "ui/core/page.hpp"
#include "ui/core/shellState.hpp"
#include "ui/view/circleButton.hpp"
#include "ui/view/recyclingGrid.hpp"
#include "ui/view/scrollHint.hpp"
#include "ui/view/skeletonView.hpp"
#include "utils/imageDecoder.hpp"
#include <atomic>
#include <borealis.hpp>
#include <stop_token>

class StoreModDetail : public Page, public ShellState {
public:
    using ReturnCallback = std::function<void(int likes, int dislikes, int downloads, bool downloaded)>;

    StoreModDetail(
        int modId,
        std::string externalId,
        std::string providerKey,
        std::string gameTid,
        std::string gameName,
        std::string gameIconKey,
        GameManager& gameManager,
        ReturnCallback onReturn = nullptr,
        ModManager* localModManager = nullptr,
        std::string gameVersion = "...",
        bool fromModList = false,
        bool directFromModList = false);
    ~StoreModDetail() override;

    // Left card
    BRLS_BIND(brls::Box, m_leftCard, "storeModDetail/leftCard");
    BRLS_BIND(brls::Label, m_leftLoading, "storeModDetail/leftLoading");
    BRLS_BIND(brls::Box, m_leftContent, "storeModDetail/leftContent");
    BRLS_BIND(brls::Image, m_modIcon, "storeModDetail/modIcon");
    BRLS_BIND(brls::Label, m_modName, "storeModDetail/modName");
    BRLS_BIND(brls::Image, m_installedIcon, "storeModDetail/installedIcon");
    BRLS_BIND(brls::Box, m_installedUpdateBadge, "storeModDetail/installedUpdateBadge");
    BRLS_BIND(brls::Image, m_iconLike, "storeModDetail/iconLike");
    BRLS_BIND(brls::Image, m_iconDownload, "storeModDetail/iconDownload");
    BRLS_BIND(brls::Image, m_iconTime, "storeModDetail/iconTime");
    BRLS_BIND(brls::Label, m_statLike, "storeModDetail/statLike");
    BRLS_BIND(brls::Label, m_statDownload, "storeModDetail/statDownload");
    BRLS_BIND(brls::Label, m_statTime, "storeModDetail/statTime");
    BRLS_BIND(brls::Box, m_tagRow, "storeModDetail/tagRow");
    BRLS_BIND(brls::Label, m_tagType, "storeModDetail/tagTypeText");
    BRLS_BIND(brls::Label, m_tagVersion, "storeModDetail/tagVersionText");
    BRLS_BIND(brls::Label, m_tagGameVersion, "storeModDetail/tagGameVersionText");
    BRLS_BIND(brls::Label, m_tagSize, "storeModDetail/tagSizeText");
    BRLS_BIND(brls::Label, m_tagAuthor, "storeModDetail/tagAuthorText");
    BRLS_BIND(brls::ScrollingFrame, m_scroll, "storeModDetail/scroll");
    BRLS_BIND(brls::Box, m_scrollContent, "storeModDetail/scrollContent");
    BRLS_BIND(ScrollHint, m_scrollHint, "storeModDetail/scrollHint");
    BRLS_BIND(brls::Label, m_descBody, "storeModDetail/descBody");

    // Middle card (screenshots + download button)
    BRLS_BIND(brls::Box, m_middleCard, "storeModDetail/middleCard");
    BRLS_BIND(SkeletonView, m_screenshotSkeleton1, "storeModDetail/screenshotSkeleton1");
    BRLS_BIND(brls::Image, m_screenshot1, "storeModDetail/screenshot1");
    BRLS_BIND(SkeletonView, m_screenshotSkeleton2, "storeModDetail/screenshotSkeleton2");
    BRLS_BIND(brls::Image, m_screenshot2, "storeModDetail/screenshot2");
    BRLS_BIND(CircleButton, m_buttonDownload, "storeModDetail/buttonDownload");

    // Right card (files & compatibility)
    BRLS_BIND(brls::Box, m_rightHintCard, "storeModDetail/rightHintCard");
    BRLS_BIND(brls::Label, m_rightHintLabel, "storeModDetail/rightHintLabel");
    BRLS_BIND(RecyclingGrid, m_fileGrid, "storeModDetail/fileGrid");

    void onContentAvailable() override;
    void onLayout() override;

private:
    std::stop_source m_stopSource;
    std::stop_source m_bgStopSource; // Screenshots & async compatibility inspection (cancelled when download starts)
    std::stop_source m_downloadStop;
    brls::GenericEvent::Subscription m_focusChangedSubscription;
    StoreModDetailManager m_manager;
    std::string m_gameName;
    std::string m_gameIconKey;
    GameManager& m_gameManager;
    ReturnCallback m_onReturn;
    ModManager* m_localModManager = nullptr;
    std::string m_gameVersion;
    bool m_fromModList = false;
    bool m_directFromModList = false;

    bool m_detailLoaded = false;
    bool m_layoutReady = false;
    bool m_userSelectedFile = false;
    std::atomic<bool> m_downloading{false};

    void setHeader();
    void setupNavigationActions();
    void popFromDetail(int popCount);
    void setupLeftCard();
    void updateScrollHintVisibility();
    void setupScreenshots();
    void setupButtons();
    void setupFileGrid();
    void loadDetail();
    void loadScreenshots();
    void loadScreenshot(int index, const std::string& url);
    void applyScreenshot(int index, imageDecoder::DecodedImage image);
    void populateFilesPanel();
    void autoSelectBestFile();
    size_t computeBestFileIndex();
    void showFilePicker();
    void inspectFileStructuresAsync();
    void updateDetail();
    void applyLocalState();
    void showChangelogDialog();
    void onDownloadAction(bool fileAlreadyChosen = false);
    void onFileCardClicked(size_t fileIndex);
    bool showDownloadedPrompt(const api::mod::ModDetail& detail, bool fileAlreadyChosen);
    void showDownloadConfirmDialog();
    void startDownload(bool updateMode);
    void finishDownloadOnMainThread(const std::string& gameTid, const std::string& gameNameEn, const std::string& gameName, const std::string& modDirName, const std::string& stagedPath, bool isZip, const std::string& modName, const std::string& note);
    void loadGameMetadata(int gameIndex, const std::string& gameTid);
    void finishUpdateOnMainThread(const std::string& stagedPath, bool isZip, const std::string& modName, const std::string& note);
    void showCompleteDialog(const std::string& message);
};
