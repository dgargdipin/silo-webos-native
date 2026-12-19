#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "platform/application.hpp"

/// Save a CDN link signed in the path, then open its Detail screen. A
/// screenshot or shared element snapshot must not give away the bearer URL.
TEST_CASE("QA Detail keeps a CDN path signature private") {
    using ui::RemoteKey;
    const std::string uri = "https://cdn.test/bcdn_token=QA_PATH_SECRET&expires=1900000000/Film.mkv";
    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now);
    auto* runtime = shell.get();
    platform::Application app(std::move(shell), {});
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    app.step(now += std::chrono::milliseconds(20), {});
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-0");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    app.step(now += std::chrono::milliseconds(20), {});
    REQUIRE(app.snapshot().state.route == "detail");
    std::string exposedBy;
    std::string label;
    for (const auto& element : app.snapshot().state.elements) {
        if (element.visible && element.text.find("QA_PATH_SECRET") != std::string::npos) {
            exposedBy = element.id;
            label = element.text;
            break;
        }
    }
    REQUIRE(app.enqueue(RemoteKey::Enter));
    app.step(now += std::chrono::milliseconds(20), {});
    const auto open = runtime->takePendingOpen();
    REQUIRE(open);
    REQUIRE(open->uri == uri);
    CAPTURE(exposedBy);
    CAPTURE(label);
    CHECK(exposedBy.empty());
}
