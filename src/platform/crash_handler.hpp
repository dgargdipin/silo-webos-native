#pragma once

#include <string>
#include <string_view>

namespace platform::crash {

// Installs async-signal-safe handlers (on a dedicated 64 KiB sigaltstack) for
// SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS, ignores SIGPIPE,
// and installs std::set_terminate() with C++ exception demangling.
// On crash, writes build, UTC time, thread id/name, ELF base (for addr2line),
// RSS/VM memory, registers/stack, route, focus, active media context, last 64
// timestamped breadcrumbs, and native backtrace directly to `logPath` +
// `crash_history.log` with fsync().
void install(std::string_view logPath, std::string_view buildVersion = {});

// Unclean-exit / webOS OOM (SIGKILL) detection via session heartbeat marker.
// Call beginSession() once right after install(), updateSessionHeartbeat()
// periodically (throttled to 5 s unless force=true), and endSession() on clean
// shutdown so an un-signalled SIGKILL / OOM kill is caught on the next launch.
void beginSession();
void updateSessionHeartbeat(bool force = false);
void endSession();

// Records a short static stage breadcrumb (safe from any thread, lock-free,
// zero alloc). Stored with monotonic ms timestamp and thread id in a 64-slot ring.
void breadcrumb(const char* tag) noexcept;

// Sets the current route/focused element (async-signal-safe fixed buffers).
void setContext(const char* route, const char* focus) noexcept;

// Sets the active media/playback context included in crash reports and OOM
// heartbeats (e.g. "item=... v=HEVC 3840x2160 dv=7 a=EAC3 pos=124s hold=None").
void setMediaContext(std::string_view summary) noexcept;

// Writes a non-signal fatal diagnostic (e.g. Wayland display loss or caught
// top-level thread exception) with full context, memory stats, and breadcrumbs.
void writeDiagnostic(const char* kind, const char* detail) noexcept;

// Appends a structured, redacted non-fatal player error or caught exception
// into `player_errors.log` (rotating at 64 KiB) and records a breadcrumb.
void logError(const char* category, std::string_view detail);

// Returns the configured crash log path (empty if not installed).
const std::string& logPath();

// Reads the previous crash/unclean-exit report if present (empty if none).
std::string readLastReport();

// Reads the rotating crash history log (empty if none).
std::string readHistoryReport();

// Reads the rotating non-fatal player error log (empty if none).
std::string readErrorLog();

// Automatic upload tracking for Ether POST /api/v2/client-logs.
bool hasPendingUpload();
std::string pendingUploadPayload();
void markUploaded();

// Removes the previous crash report file (and upload marker).
void clearLastReport();

} // namespace platform::crash
