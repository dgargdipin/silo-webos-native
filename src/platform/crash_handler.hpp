#pragma once

#include <string>
#include <string_view>

namespace platform::crash {

// Installs async-signal-safe handlers for SIGSEGV, SIGABRT, SIGBUS, SIGFPE,
// SIGILL and std::set_terminate(). On crash, writes signal, fault address,
// last 16 stage breadcrumbs, and native backtrace directly to `logPath`.
void install(std::string_view logPath);

// Records a short static stage breadcrumb (safe from any thread, zero alloc).
// Example: "play:begin", "open:range", "render:playback", "route:detail".
void breadcrumb(const char* tag) noexcept;

// Sets the last human-safe context string (e.g. route/focusedElement), truncated
// to 95 chars; async-signal-safe via double-buffered fixed array.
void setContext(const char* route, const char* focus) noexcept;

// Writes a non-signal fatal diagnostic (e.g. Wayland display loss) with the
// current route, focus, and breadcrumb ring to the configured crash log.
void writeDiagnostic(const char* kind, const char* detail) noexcept;

// Returns the configured crash log path (empty if not installed).
const std::string& logPath();

// Reads the previous crash report if present (empty string if none).
std::string readLastReport();

// Removes the previous crash report file.
void clearLastReport();

} // namespace platform::crash
