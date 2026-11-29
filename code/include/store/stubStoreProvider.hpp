/**
 * StubStoreProvider - Temporary mock store provider for UI decoupling validation
 */

#pragma once

#include "store/modStoreProvider.hpp"

class StubStoreProvider final : public IModStoreProvider {
public:
    StoreProviderId id() const override { return StoreProviderId::Stub; }
    std::string providerKey() const override { return "stub"; }
    std::string displayName() const override { return "Store (Offline Stub)"; }
    bool supportsCategories() const override { return true; }
    bool supportsSorting() const override { return true; }
    bool supportsScreenshots() const override { return false; }

    api::game::GameListResult fetchGameList(
        int page,
        int limit,
        const std::string& keyword,
        StoreGameFilter filter,
        const std::vector<uint64_t>& installedTids,
        std::stop_token token) override;

    api::game::NameResult fetchGameName(const std::string& tid, std::stop_token token) override;

    api::game::IconResult fetchGameIcon(
        const std::string& gameTid,
        const api::game::IconCacheValidator& validator,
        std::stop_token token) override;

    StoreCategoryListResult fetchCategories(
        const std::string& gameTid,
        const std::string& gameNameHint,
        std::stop_token token) override;

    api::mod::ModListResult fetchModList(
        const StoreModQuery& query,
        std::stop_token token) override;

    api::mod::ModDetailResult fetchModDetail(
        const StoreModDetailRequest& request,
        std::stop_token token) override;

    bool inspectFileStructure(
        api::mod::StoreFileInfo& file,
        std::stop_token token) override;

    api::mod::ScreenshotResult fetchScreenshot(
        const std::string& imageUrl,
        std::stop_token token) override;

    api::ApiResult downloadModFile(
        const api::mod::StoreFileInfo& file,
        const std::string& destPath,
        DownloadProgressCallback progress,
        std::stop_token token) override;

    api::mod::ModUpdateCheckResult checkModUpdates(
        const std::string& gameTid,
        const std::string& modsJson,
        std::stop_token token) override;
};
