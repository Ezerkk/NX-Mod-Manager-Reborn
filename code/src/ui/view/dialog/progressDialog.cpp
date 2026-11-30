/**
 * ProgressDialog - 进度对话框实现
 *
 * Uses an RAII sentinel view attached to the dialog content box so static view
 * pointers are ALWAYS cleared immediately when the dialog is closed OR replaced
 * by CustomDialog::show(), preventing dangling pointer writes from queued sync tasks.
 */

#include "ui/view/dialog/progressDialog.hpp"
#include <borealis/core/application.hpp>
#include <cstdio>

namespace {

class ProgressDialogSentinel;

ProgressDialogSentinel* s_activeSentinel = nullptr;
brls::Label* s_title = nullptr;          // 标题文本
brls::Label* s_left = nullptr;           // 左侧进度文本
brls::Label* s_right = nullptr;          // 右侧进度文本
brls::Rectangle* s_mainFill = nullptr;   // 主进度条填充区域
brls::Label* s_percentage = nullptr;     // 主进度百分比文本
brls::Rectangle* s_subFill = nullptr;    // 副进度条填充区域

void clearRefs() {
    s_activeSentinel = nullptr;
    s_title = nullptr;
    s_left = nullptr;
    s_right = nullptr;
    s_mainFill = nullptr;
    s_percentage = nullptr;
    s_subFill = nullptr;
}

class ProgressDialogSentinel final : public brls::Box {
public:
    ProgressDialogSentinel() {
        setVisibility(brls::Visibility::GONE);
        setFocusable(false);
    }
    ~ProgressDialogSentinel() override {
        if (s_activeSentinel == this) {
            clearRefs();
        }
    }
};

} // namespace

namespace ProgressDialog {

void show(const std::string& title, std::vector<CustomDialog::ButtonConfig> buttons, std::function<void()> bAction)
{
    auto* content = dynamic_cast<brls::Box*>(brls::View::createFromXMLResource("view/dialog/progressDialog.xml"));
    if (!content) return;

    auto* sentinel = new ProgressDialogSentinel();
    content->addView(sentinel);

    auto* newTitle = dynamic_cast<brls::Label*>(content->getView("progress_dialog/text"));
    auto* newLeft = dynamic_cast<brls::Label*>(content->getView("progress_dialog/leftText"));
    auto* newRight = dynamic_cast<brls::Label*>(content->getView("progress_dialog/rightText"));
    auto* newMainFill = dynamic_cast<brls::Rectangle*>(content->getView("progress_dialog/mainFill"));
    auto* newPercentage = dynamic_cast<brls::Label*>(content->getView("progress_dialog/percentage"));
    auto* newSubFill = dynamic_cast<brls::Rectangle*>(content->getView("progress_dialog/subFill"));

    s_activeSentinel = sentinel;
    s_title = newTitle;
    s_left = newLeft;
    s_right = newRight;
    s_mainFill = newMainFill;
    s_percentage = newPercentage;
    s_subFill = newSubFill;

    if (s_title) s_title->setText(title);
    resetMainProgressColor();

    auto* dlg = new CustomDialog(content);
    for (auto& btn : buttons) {
        dlg->addButton(std::move(btn.label), std::move(btn.cb));
    }
    if (bAction) dlg->onB(std::move(bAction));
    dlg->open();
}

void setTitle(const std::string& text) {
    if (s_activeSentinel && s_title) s_title->setText(text);
}

void setLeftText(const std::string& text) {
    if (s_activeSentinel && s_left) s_left->setText(text);
}

void setRightText(const std::string& text) {
    if (s_activeSentinel && s_right) s_right->setText(text);
}

void setMainProgress(float percent) {
    if (!s_activeSentinel) return;
    if (percent < 0.0f) percent = 0.0f;
    if (percent > 100.0f) percent = 100.0f;
    if (s_mainFill) s_mainFill->setWidthPercentage(percent);
    if (s_percentage) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f%%", percent);
        s_percentage->setText(buf);
    }
}

void setMainProgressColor(NVGcolor color) {
    if (s_activeSentinel && s_mainFill) s_mainFill->setColor(color);
}

void resetMainProgressColor() {
    setMainProgressColor(brls::Application::getTheme().getColor("app/progressFill"));
}

void setSubProgress(int64_t written, int64_t total) {
    if (!s_activeSentinel || !s_subFill) return;
    if (written > 0 && total > 0) {
        s_subFill->setVisibility(brls::Visibility::VISIBLE);
        float pct = written * 100.0f / total;
        if (pct > 100.0f) pct = 100.0f;
        s_subFill->setWidthPercentage(pct);
    } else {
        s_subFill->setVisibility(brls::Visibility::INVISIBLE);
    }
}

void hideSubProgress() {
    if (s_activeSentinel && s_subFill) s_subFill->setVisibility(brls::Visibility::INVISIBLE);
}

void hideButtons() {
    CustomDialog::hideButtons();
}

void close(std::function<void()> cb) {
    clearRefs();
    CustomDialog::close(std::move(cb));
}

} // namespace ProgressDialog
