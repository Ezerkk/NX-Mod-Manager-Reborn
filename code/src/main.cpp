/**
 * 程序入口文件
 *
 * 初始化全局 Shell 和 Home 页面所需的基础模块，并加载 Home 根页面。
 * 其他业务页面将在后续迁移过程中逐项加入。
 */

#include "common/settings.hpp"
#include "common/config.hpp"
#include "core/appUpdater.hpp"
#include "core/audio.hpp"
#include "core/device.hpp"
#include "core/frameQueue.hpp"
#include "store/gameBananaProvider.hpp"
#include "store/githubCheatsProvider.hpp"
#include "store/githubSwitchModsProvider.hpp"
#include "store/storeProviderRegistry.hpp"
#include "ui/activity/shellActivity.hpp"
#include "ui/page/home.hpp"
#include "ui/page/search.hpp"
#include "ui/theme/theme.hpp"
#include "ui/view/capsuleBadge.hpp"
#include "ui/view/circleButton.hpp"
#include "ui/view/dialog/customDialog.hpp"
#include "ui/view/gradientBox.hpp"
#include "ui/view/keyboard.hpp"
#include "ui/view/qrCode.hpp"
#include "ui/view/recyclingGrid.hpp"
#include "ui/view/scrollHint.hpp"
#include "ui/view/sectionTitle.hpp"
#include "ui/view/skeletonView.hpp"
#include "ui/view/shell/capsuleHints.hpp"
#include "utils/appLog.hpp"
#include "utils/cheatSanitizer.hpp"
#include "utils/gameNacp.hpp"
#include "utils/http.hpp"
#include "utils/pinYinCvt.hpp"
#include "utils/threadPool.hpp"
#include <borealis.hpp>
#include <cstdlib>
#include <string>
#include <switch.h>

int main(int argc, char* argv[]) {
    // 保存当前 NRO 路径，供应用更新完成后替换并重启
    config::setNroPath(argv[0]);

    Settings::load();
    appLog::init();
    cheatSanitizer::cleanupEmptyTogglesOnSd();

    // 应用用户选择的语言（必须在框架加载翻译前设置）
    std::string language = Settings::getString("UI", "language", "auto");
    if (language != "auto") brls::Platform::APP_LOCALE_DEFAULT = language;

    if (!brls::Application::init()) {
        appLog::error("Boot", "brls::Application::init() failed");
        appLog::shutdown();
        return EXIT_FAILURE;
    }
    appLog::attachBorealisLogger();
    appLog::info("Boot", "Borealis initialized (lang=" + language + ")");

    // 初始化 HTTP 模块
    http::init();

    // 注册在线商店提供者 (GameBanana + Switch Graphics/Patches + GitHub Cheats)
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GameBananaProvider>());
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubSwitchModsProvider>(StoreProviderId::CucholixMods));
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubSwitchModsProvider>(StoreProviderId::TheBoy181Mods));
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubSwitchModsProvider>(StoreProviderId::KenjiNxMods));
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubSwitchModsProvider>(StoreProviderId::StevensNdMods));
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubSwitchModsProvider>(StoreProviderId::StevensNdUnrealMods));
    StoreProviderRegistry::instance().registerProvider(std::make_shared<GitHubCheatsProvider>());

    // 初始化 NACP 服务
    gameNacp::init();

#ifdef NXLINK
    nxlinkStdio();
#endif

    // 初始化拼音引擎（加载字典）
    pinYinCvt::init();

    brls::Application::createWindow("NX Mod Manager Reborn");

    // 初始化全局逐帧任务队列
    FrameQueue::initialize();

    // 应用用户选择的主题模式（必须在创建窗口之后）
    std::string theme = Settings::getString("UI", "theme", "auto");
    if (theme == "light") brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::LIGHT);
    else if (theme == "dark") brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);

    // 注册应用自定义的深色和浅色主题颜色
    initTheme();

    Audio audio(Settings::getBool("Audio", "muted", false));

    // 开启系统截图和录屏权限
    brls::Application::getPlatform()->forceEnableGamePlayRecording();

    brls::Application::registerXMLView("RecyclingGrid", RecyclingGrid::create);
    brls::Application::registerXMLView("SkeletonView", SkeletonView::create);
    brls::Application::registerXMLView("Keyboard", Keyboard::create);
    brls::Application::registerXMLView("ResultButtonGrid", ResultButtonGrid::create);
    brls::Application::registerXMLView("CapsuleBadge", CapsuleBadge::create);
    brls::Application::registerXMLView("ScrollHint", ScrollHint::create);
    brls::Application::registerXMLView("SectionTitle", SectionTitle::create);
    brls::Application::registerXMLView("GradientBox", GradientBox::create);
    brls::Application::registerXMLView("CircleButton", CircleButton::create);
    brls::Application::registerXMLView("QrCode", QrCode::create);
    brls::Application::registerXMLView("DialogButton", DialogButton::create);
    brls::Application::registerXMLView("DialogButtonBox", DialogButtonBox::create);
    brls::Application::registerXMLView("CapsuleHints", CapsuleHints::create);

    // 禁用动画
    brls::Application::getStyle().addMetric("brls/animations/show", 0.0f);

    // 禁用框架默认的全局退出（Switch 上为 + 键）
    brls::Application::setGlobalQuit(false);

    // 长时间任务期间禁止息屏，应用退出时恢复系统默认行为
    // ExitEvent fires inside Application::exit() BEFORE Application::clear() destroys UI pages
    // and BEFORE SwitchPlatform/deko3d is destroyed — stop audio, HTTP transfers, FrameQueue & workers first!
    brls::Application::getPlatform()->disableScreenDimming(true);
    brls::Application::getExitEvent()->subscribe([&audio] {
        appLog::info("Shutdown", "ExitEvent start");
        config::setAppExiting(true);
        brls::Application::getPlatform()->disableScreenDimming(false);
        appLog::info("Shutdown", "Stopping Audio (audren)");
        audio.shutdown();
        appLog::info("Shutdown", "Cancelling HTTP transfers");
        http::cancelAll();
        appLog::info("Shutdown", "Stopping FrameQueue");
        FrameQueue::shutdown();
        appLog::info("Shutdown", "Stopping ThreadPool");
        ThreadPool::instance().shutdown();
        appLog::info("Shutdown", "ExitEvent complete -> entering Application::clear()");
    });

    // 推送全局 Shell Activity，普通页面由其内部 PageHost 管理
    appLog::info("Boot", "Pushing ShellActivity(Home)");
    brls::Application::pushActivity(new ShellActivity(new Home()), brls::TransitionAnimation::NONE);

    while (brls::Application::mainLoop()) {
    }

    appLog::info("Shutdown", "mainLoop() exited");
    appLog::detachBorealisLogger();

    // Idempotent post-loop teardown (all UI pages and worker threads are already cleanly stopped)
    audio.shutdown();
    http::cancelAll();
    ThreadPool::instance().shutdown();
    FrameQueue::shutdown();
    deviceControl::CpuBoost::disable();
    deviceControl::HomeButton::enable();
    appLog::info("Shutdown", "Cleaning up gameNacp (libnxtc/ns)");
    gameNacp::cleanup();
    appLog::info("Shutdown", "Cleaning up HTTP (libcurl)");
    http::cleanup();
    if (AppUpdater::instance().hasPendingInstall()) {
        appLog::info("Updater", "Applying pending NRO update after mainLoop exit");
        if (AppUpdater::instance().install()) {
            AppUpdater::instance().scheduleRestart();
        } else {
            appLog::error("Updater", "Pending NRO update install failed; keeping previous binary");
        }
    }
    appLog::shutdown();

    return EXIT_SUCCESS;
}
