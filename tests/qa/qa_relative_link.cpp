#include <doctest.h>

#include <chrono>
#include <string>

#include "platform/shell_runtime.hpp"

/// A proxy accepts a signed path relative to its media root in the file
/// parameter. Keep its credentials off Home while preserving the original URL.
TEST_CASE("QA Home hides the signature of a relative proxy file link") {
    using ui::RemoteKey;
    ui::FrameTime now{};
    platform::ShellRuntime shell(now);
    const std::string link = "https://proxy.test/play?file=%2Fmovies%2FDune.mkv"
                             "%3Fsig%3DQA_INNER%26expires%3D1900000000&sig=QA_OUTER";
    std::string error;
    REQUIRE_MESSAGE(shell.submit(platform::ShellRuntime::CommandOp::AddSource, RemoteKey::Enter,
                                 link, error) != 0, error);
    shell.step(now += std::chrono::milliseconds(20));
    REQUIRE(shell.route() == "home");
    REQUIRE(shell.focusedId() == "home-ra-0");
    const auto* preview = ui::findElement(shell.root(), "home-marquee-title");
    REQUIRE(preview);
    REQUIRE(preview->visible);
    const auto title = preview->text;
    REQUIRE_FALSE(title.empty());
    REQUIRE(shell.openSavedSource(link));
    const auto pending = shell.takePendingOpen();
    REQUIRE(pending);
    REQUIRE(pending->uri == link);
    CAPTURE(title);
    CHECK(title.find("QA_OUTER") == std::string::npos);
    CHECK(title.find("QA_INNER") == std::string::npos);
}
