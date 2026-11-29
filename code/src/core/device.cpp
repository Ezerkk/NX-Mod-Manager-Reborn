/**
 * Device - Switch 设备信息与控制能力封装
 */

#include "core/device.hpp"
#include "common/settings.hpp"

#include <malloc.h>
#include <switch.h>

extern AppletType __nx_applet_type;  // libnx 当前 Applet 类型
extern char* fake_heap_start;        // libnx fake heap 起始地址
extern char* fake_heap_end;          // libnx fake heap 结束地址

namespace deviceInfo::Memory {

HeapUsage getHeapUsage() {
    struct mallinfo mi = mallinfo();
    return {
        static_cast<uint64_t>(mi.uordblks) / (1024 * 1024),
        static_cast<uint64_t>(fake_heap_end - fake_heap_start) / (1024 * 1024)
    };
}

} // namespace deviceInfo::Memory

namespace deviceInfo::Network {

bool isAvailable() {
    NifmInternetConnectionType type = NifmInternetConnectionType_WiFi;
    u32 strength = 0;
    NifmInternetConnectionStatus status = NifmInternetConnectionStatus_ConnectingUnknown1;
    return R_SUCCEEDED(nifmGetInternetConnectionStatus(&type, &strength, &status)) &&
           status == NifmInternetConnectionStatus_Connected;
}

} // namespace deviceInfo::Network

namespace deviceInfo::Identity {

/** @brief 从 Switch 设置服务读取设备 ID */
static uint64_t fetchFromSwitch() {
    uint64_t value = 0;
    if (R_SUCCEEDED(setcalInitialize())) {
        setcalGetDeviceId(&value);
        setcalExit();
    }
    return value;
}

uint64_t getDeviceId() {
    static uint64_t id = fetchFromSwitch();
    return id;
}

} // namespace deviceInfo::Identity

namespace deviceControl::HomeButton {

static bool g_homeBlocked = false;
static bool g_hiddbgActive = false;
static bool g_hidsysActive = false;

void disable() {
    if (g_homeBlocked) return;
    if (__nx_applet_type == AppletType_Application) {
        appletBeginBlockingHomeButtonShortAndLongPressed(0);
        g_homeBlocked = true;
    } else {
        if (R_SUCCEEDED(hiddbgInitialize())) g_hiddbgActive = true;
        if (R_SUCCEEDED(hidsysInitialize())) g_hidsysActive = true;
        if (g_hiddbgActive) {
            hiddbgDeactivateHomeButton();
            g_homeBlocked = true;
        } else {
            if (g_hidsysActive) { hidsysExit(); g_hidsysActive = false; }
        }
    }
}

void enable() {
    if (!g_homeBlocked) return;
    if (__nx_applet_type == AppletType_Application) {
        appletEndBlockingHomeButtonShortAndLongPressed();
    } else {
        if (g_hidsysActive) {
            hidsysActivateHomeButton();
            hidsysExit();
            g_hidsysActive = false;
        }
        if (g_hiddbgActive) {
            hiddbgExit();
            g_hiddbgActive = false;
        }
    }
    g_homeBlocked = false;
}

} // namespace deviceControl::HomeButton

namespace deviceControl::CpuBoost {

static bool g_boostActive = false;

void enableFastLoad() {
    if (!Settings::getBool("Performance", "cpuBoost", true)) return;
    if (R_SUCCEEDED(appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad))) {
        g_boostActive = true;
    }
}

void disable() {
    if (!g_boostActive) return;
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    g_boostActive = false;
}

} // namespace deviceControl::CpuBoost
