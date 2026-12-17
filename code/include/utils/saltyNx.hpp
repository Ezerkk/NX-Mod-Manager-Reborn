/**
 * saltyNx - detection of the SaltyNX sysmodule (FPSLocker / ReverseNX backend) (GPL-2.0)
 *
 * SaltyNX injects its core into every game at boot and walks the loaded modules. Games running an extra code module
 * (exlaunch / skyline subsdk + custom main.npdm) can crash before their first frame while it does so; seen on this
 * project's crash reports as a Data Abort in rtld called from saltynx_core. SaltyNX skips titles listed with an
 * "X" prefix in sdmc:/SaltySD/exceptions.txt.
 */
#pragma once

#include <string>

namespace saltyNx {

/** @brief True when the SaltyNX sysmodule is installed and set to start at boot */
bool isActive();

/** @brief True when SaltyNX is active and would inject into the given title (no "X<TID>" line in exceptions.txt) */
bool injectsInto(const std::string& tid);

/** @brief Multi-line diagnostic summary: sysmodule state, exceptions.txt entries and plugins */
std::string diagnosticSummary();

} // namespace saltyNx
