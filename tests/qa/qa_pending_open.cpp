#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "platform/application.hpp"

/// The TV has not exported the video plane yet. On the still-visible list
/// press OK again, then Back before the next paint. Both opens are cancelled.
TEST_CASE("QA Back cancels a queued retry while waiting for the video plane") {
    using ui::RemoteKey;
    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now, "", true);
    REQUIRE(shell->addSource("https://cdn.test/film.mkv").outcome ==
            platform::SourceOutcome::SessionOnly);
    int opens = 0;
    platform::PlayerBinding binding;
    binding.open = [&](const auto&, const auto&, auto&) {
        ++opens;
        return platform::PlayerBinding::OpenState::Probing;
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    platform::Application app(std::move(shell), std::move(binding));
    const auto frame = [&](bool ready) {
        now += std::chrono::milliseconds(20);
        app.step(now, {ready, ready ? "qa-window" : ""});
    };
    REQUIRE(app.enqueue(RemoteKey::Enter));
    frame(false);
    REQUIRE(app.snapshot().state.route == "sources");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    const auto back = app.submit({platform::AppCommand::Kind::Key, RemoteKey::Back});
    REQUIRE(back.accepted);
    frame(false);
    REQUIRE(app.completion(back.id).state == platform::CommandResult::State::Applied);
    REQUIRE(opens == 0);
    frame(true);
    CAPTURE(app.snapshot().state.route);
    CAPTURE(app.snapshot().playerOwnsSurface);
    CHECK(opens == 0);
}
