#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/crash_handler.hpp"

namespace {

std::filesystem::path makeTempDir(const char* suffix) {
    const auto base = std::filesystem::temp_directory_path();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = base / ("silo_crash_test_" + std::string(suffix) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

} // namespace

TEST_CASE("crash handler records build, media context, redacted errors, and OOM unclean exits") {
    const auto dir = makeTempDir("oom");
    const std::string logPath = (dir / "last_crash.log").string();

    platform::crash::install(logPath, "test-sha-123");
    platform::crash::setContext("player", "hud-play");
    platform::crash::setMediaContext("v=HEVC 3840x2160 dv=7 a=EAC3 pos=420s");
    platform::crash::breadcrumb("play:open");
    platform::crash::breadcrumb("core:refill-enter");

    // 1. writeDiagnostic populates report + history + pendingUpload.
    platform::crash::writeDiagnostic("test_diag", "synthetic fault");
    const std::string report = platform::crash::readLastReport();
    CHECK(report.find("kind: test_diag") != std::string::npos);
    CHECK(report.find("build: test-sha-123") != std::string::npos);
    CHECK(report.find("route: player") != std::string::npos);
    CHECK(report.find("media: v=HEVC 3840x2160 dv=7 a=EAC3 pos=420s") != std::string::npos);
    CHECK(report.find("core:refill-enter") != std::string::npos);
    CHECK(platform::crash::hasPendingUpload());

    platform::crash::markUploaded();
    CHECK_FALSE(platform::crash::hasPendingUpload());

    // 2. logError redacts credentials/tokens and appends to player_errors.log.
    platform::crash::logError("playback_fail",
                              "failed https://user:secret@cdn.example.com/file.mkv?token=abc123");
    const std::string errLog = platform::crash::readErrorLog();
    CHECK(errLog.find("[playback_fail]") != std::string::npos);
    CHECK(errLog.find("secret") == std::string::npos);
    CHECK(errLog.find("abc123") == std::string::npos);

    // 3. Clean session lifecycle does not trigger unclean exit report.
    platform::crash::clearLastReport();
    platform::crash::beginSession();
    platform::crash::updateSessionHeartbeat(true);
    platform::crash::endSession();
    platform::crash::beginSession();
    CHECK(platform::crash::readLastReport().empty());

    // 4. Unclean exit (session_alive.log left behind without endSession) synthesizes OOM report.
    platform::crash::setContext("player", "video");
    platform::crash::setMediaContext("v=HEVC 3840x2160 pos=915s");
    platform::crash::updateSessionHeartbeat(true);
    // Simulate process restart after SIGKILL (no endSession called):
    platform::crash::beginSession();
    const std::string oomReport = platform::crash::readLastReport();
    CHECK(oomReport.find("unclean_exit_sigkill_or_oom") != std::string::npos);
    CHECK(oomReport.find("v=HEVC 3840x2160 pos=915s") != std::string::npos);
    CHECK(platform::crash::hasPendingUpload());
    CHECK(platform::crash::pendingUploadPayload().find("recent player_errors.log") !=
          std::string::npos);

    platform::crash::endSession();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
