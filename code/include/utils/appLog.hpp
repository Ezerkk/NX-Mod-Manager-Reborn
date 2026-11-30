/**
 * appLog - Persistent session diagnostics logger & SD log bundle exporter (GPL-2.0)
 *
 * Writes immediately-flushed timestamped diagnostics to /config/NX-Mod-Manager/logs/session.log
 * (rotating the prior run to previous_session.log so exit crashes remain inspectable on next launch)
 * and provides collectDiagnosticBundle() for the Utilities -> Collect Logs action.
 */

#pragma once

#include <string>

namespace appLog {

struct CollectResult {
    bool success = false;
    std::string exportDir;
    int copiedCrashReports = 0;
    int totalFiles = 0;
    std::string error;
};

/** @brief Rotate prior session.log -> previous_session.log and open fresh session log */
void init();

/** @brief Mirror Borealis warnings/errors into session.log (call after brls::Application::init) */
void attachBorealisLogger();

/** @brief Unsubscribe Borealis logger mirror (idempotent, safe before teardown) */
void detachBorealisLogger();

/** @brief Flush and close session log cleanly */
void shutdown();

/** @brief Append an immediately-flushed INFO line */
void info(const char* tag, const std::string& message);

/** @brief Append an immediately-flushed WARN line */
void warn(const char* tag, const std::string& message);

/** @brief Append an immediately-flushed ERROR line */
void error(const char* tag, const std::string& message);

/**
 * @brief Export a complete diagnostic bundle to /NX-Mod-Manager-Logs/ on the SD card:
 *   - diagnostic_report.txt (system summary + tails of previous & current session logs)
 *   - session.log (current session)
 *   - previous_session.log (prior session, preserving shutdown trace if it crashed on exit)
 *   - setting.json (current app settings)
 *   - crash_reports/*.log (up to 3 newest Atmosphere crash reports if present)
 */
CollectResult collectDiagnosticBundle(const std::string& extraContext = "");

} // namespace appLog
