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
    if (file.isCheatPack) {
        meta = "[OK] " + brls::getStr("page/storeModDetail/compatSwitchReady") + " [cheats · All Versions]";
    } else if (file.isRawCheatTxt) {
        meta = "[OK] " + brls::getStr("page/storeModDetail/compatSwitchReady") + " [cheats]";
        if (!file.buildId.empty()) meta += " · BID: " + file.buildId;
    } else if (!file.structureChecked) {
        meta = brls::getStr("page/storeModDetail/compatChecking");
    } else {
        switch (file.compatibility) {
            case api::mod::StoreFileCompat::Compatible:
                meta = "[OK] " + brls::getStr("page/storeModDetail/compatSwitchReady");
                if (!file.compatibilitySummary.empty()) meta += " " + file.compatibilitySummary;
                break;
            case api::mod::StoreFileCompat::AutoAdapt:
                meta = "[AUTO] " + brls::getStr("page/storeModDetail/compatSwitchAuto");
                if (!file.compatibilitySummary.empty()) meta += " " + file.compatibilitySummary;
                break;
            case api::mod::StoreFileCompat::Incompatible:
                meta = "[!] " + brls::getStr(file.hasPcModManagerPkg
                    ? "page/storeModDetail/compatIncompatiblePcManager"
                    : (file.hasPcFiles
                        ? "page/storeModDetail/compatIncompatiblePc"
                        : "page/storeModDetail/compatIncompatible"));
                if (!file.compatibilitySummary.empty()) meta += " " + file.compatibilitySummary;
                break;
            case api::mod::StoreFileCompat::Unknown:
            default:
                meta = !file.compatibilitySummary.empty()
                    ? file.compatibilitySummary
                    : brls::getStr("page/storeModDetail/compatUnknown");
                break;
        }
    }

    if (file.hasLooseUiIcons) {
        meta += "\n" + brls::getStr("page/storeModDetail/compatLooseUiIcons");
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
