#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "platform/application.hpp"

/// A saved download now returns HTTP 403. The viewer wants to remove the
/// expired link with the remote to make room for a freshly signed one.
TEST_CASE("QA Sources offers removal after a signed download expires") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    using Open = platform::PlayerBinding::OpenState;
    const std::string uri = "https://cdn.test/Episode.mkv?sig=QA_EXPIRED";
    int attempts = 0;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& link, const auto&, auto&) {
        REQUIRE(link == uri);
        ++attempts;
        return Open::Probing;
    };
    binding.poll = [](std::string& error) {
        error = "media open failed: avformat_open_input failed (range-avio): HTTP 403";
        return Open::Failed;
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now);
    auto* browser = shell.get();
    platform::Application app(std::move(shell), std::move(binding));
    const auto frame = [&] { app.step(now += 20ms, {true, "qa-window"}); };
    const auto press = [&](RemoteKey key) {
        REQUIRE(app.enqueue(key));
        frame();
    };
    const auto canRemove = [&] {
        const auto* remove = ui::findElement(browser->root(), ui::SourcesScreen::kRemoveId);
        return remove && remove->visible && remove->enabled && remove->focusable;
    };
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    frame();
    press(RemoteKey::Up);
    press(RemoteKey::Right);
    REQUIRE(browser->focusedId() == "topbar-sources");
    press(RemoteKey::Enter);
    press(RemoteKey::Down);
    REQUIRE(browser->route() == "sources");
    press(RemoteKey::Enter);
    REQUIRE(attempts == 1);
    frame();
    REQUIRE_FALSE(app.snapshot().playerOwnsSurface);
    const auto failure = browser->sourceStatus();
    REQUIRE(failure.find("403") != std::string::npos);
    if (!canRemove()) press(RemoteKey::LongPress);
    if (!canRemove()) press(RemoteKey::Enter);
    frame();
    CAPTURE(failure);
    CAPTURE(browser->focusedId());
    CAPTURE(attempts);
    CHECK(canRemove());
}
