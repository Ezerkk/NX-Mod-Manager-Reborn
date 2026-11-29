/**
 * StoreFileCard - Downloadable mod/cheat file card with compatibility badge
 */

#pragma once

#include "api/mod.hpp"
#include "ui/view/recyclingGrid.hpp"
#include <borealis.hpp>

class StoreFileCard : public RecyclingGridItem {
public:
    StoreFileCard();

    void setFile(const api::mod::StoreFileInfo& file, bool selected);

    static RecyclingGridItem* create();

private:
    BRLS_BIND(brls::Label, m_name, "storeFileCard/name");
    BRLS_BIND(brls::Label, m_size, "storeFileCard/size");
    BRLS_BIND(brls::Label, m_meta, "storeFileCard/meta");
};
