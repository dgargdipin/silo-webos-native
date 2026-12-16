#include <doctest.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include "media/sources_model.hpp"
#include "platform/application.hpp"

/// The TV has not exported the video plane yet. On the still-visible list
/// press OK again, then Back before the next paint. Both opens are cancelled.
TEST_CASE("QA Back cancels a queued retry while waiting for the video plane") {
    using ui::RemoteKey;
    ui::FrameTime now{};
    const std::string uri = "https://cdn.test/film.mkv";
    const std::filesystem::path sourcesPath =
        std::filesystem::temp_directory_path() / "silo-qa-pending-open-sources.json";
    media::SourcesModel sources;
    std::string sourceError;
    REQUIRE_MESSAGE(sources.add(uri, sourceError), sourceError);
    REQUIRE(sources.save(sourcesPath.string()).status == media::StoreStatus::Ok);
    auto shell = std::make_unique<platform::ShellRuntime>(now, sourcesPath.string());
    std::remove(sourcesPath.string().c_str());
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
    REQUIRE(app.submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
    frame(false);
    REQUIRE(app.snapshot().state.route == "home");
    REQUIRE(app.submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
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
