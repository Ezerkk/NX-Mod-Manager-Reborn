/**
 * StoreFileCard implementation
 */

#include "ui/view/storeFileCard.hpp"
#include "utils/format.hpp"
#include <borealis/core/i18n.hpp>

StoreFileCard::StoreFileCard() {
    inflateFromXMLRes("xml/view/storeFileCard.xml");
}

void StoreFileCard::setFile(const api::mod::StoreFileInfo& file, bool selected) {
    std::string prefix = selected ? "● " : "";
    m_name->setText(prefix + file.fileName);
    m_size->setText(file.fileSize > 0 ? format::fileSize(file.fileSize) : "");

    std::string meta;
    if (!file.compatibilitySummary.empty()) {
        meta = file.compatibilitySummary;
    } else if (file.isRawCheatTxt) {
        meta = "[cheats]";
        if (!file.buildId.empty()) meta += " Build ID: " + file.buildId;
    } else if (file.structureChecked) {
        meta = brls::getStr("page/storeModDetail/compatUnknown");
    } else {
        meta = brls::getStr("page/storeModDetail/compatChecking");
    }

    if (!file.description.empty()) {
        meta += "\n" + file.description;
    }
    if (!file.dateAdded.empty()) {
        meta += "\n" + format::timeAgo(file.dateAdded);
    }

    m_meta->setText(meta);
}

RecyclingGridItem* StoreFileCard::create() {
    return new StoreFileCard();
}
