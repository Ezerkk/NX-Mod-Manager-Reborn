/**
 * StoreFileListDS - Data source for StoreModDetail downloadable files grid
 */

#pragma once

#include "api/mod.hpp"
#include "ui/view/recyclingGrid.hpp"
#include "ui/view/storeFileCard.hpp"
#include <functional>
#include <utility>
#include <vector>

class StoreFileListDS : public RecyclingGridDataSource {
public:
    StoreFileListDS(
        std::vector<api::mod::StoreFileInfo>& files,
        std::function<size_t()> selectedIndexProvider,
        std::function<void(size_t)> onSelected)
        : m_files(files)
        , m_selectedIndexProvider(std::move(selectedIndexProvider))
        , m_onSelected(std::move(onSelected)) {}

    size_t getItemCount() override { return m_files.size(); }

    RecyclingGridItem* cellForRow(RecyclingGrid* grid, size_t index) override {
        auto* card = static_cast<StoreFileCard*>(grid->dequeueReusableCell("StoreFileCard"));
        size_t sel = m_selectedIndexProvider ? m_selectedIndexProvider() : 0;
        card->setFile(m_files[index], index == sel);
        return card;
    }

    void onItemSelected(RecyclingGrid*, size_t index) override {
        if (m_onSelected) m_onSelected(index);
    }

    void clearData() override {}

private:
    std::vector<api::mod::StoreFileInfo>& m_files;
    std::function<size_t()> m_selectedIndexProvider;
    std::function<void(size_t)> m_onSelected;
};
