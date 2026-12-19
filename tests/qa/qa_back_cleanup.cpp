#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "media/player_session.hpp"
#include "platform/application.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Press Back to hide the controls, then Back to leave a playing movie.
/// When the pipeline refuses Unload, the list must retain the failure.
TEST_CASE("QA Back keeps a failed Unload visible on Sources") {
    using ui::RemoteKey;
    testsupport::VirtualClock clock(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    testsupport::ScriptedMediaIo io;
    player::Demuxer fixture;
    std::string error;
    REQUIRE_MESSAGE(fixture.open(SILO_FIXTURE_DIR "/spike-clear.mkv", error), error);
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->streams = fixture.streams();
    io.inventory->durationNs = fixture.durationNs();
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.unloadOk = false;
    behavior.inlineLoadCompleted = 1;
    behavior.playingBeforePlayReturns = true;
    behavior.framePerAcceptedVideo = true;
    media::PlayerSession session(io, std::make_unique<testsupport::ScriptedPipeline>(clock, behavior));

    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now, "", true);
    bool stopping = false;
    platform::PlayerBinding binding;
    binding.open = [&](const std::string& uri, const auto& window, auto& why) {
        media::PlaybackRequest req;
        req.source.uri = uri;
        req.windowId = window;
        REQUIRE_MESSAGE(session.open(req, why), why);
        session.tick(clock.advance(16'000'000));
        REQUIRE(io.selection.has_value());
        io.pushVideo(io.selection->video, 0);
        for (int i = 0; i < 10 && !session.snapshot().firstFrameSeen; ++i)
            session.tick(clock.advance(16'000'000));
        REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);
        REQUIRE(session.snapshot().firstFrameSeen);
        return platform::PlayerBinding::OpenState::Opened;
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    binding.active = [&] { return session.snapshot().phase != media::SessionPhase::Terminal; };
    binding.playingObserved = [&] { return session.snapshot().playingObserved; };
    binding.stop = [&](const std::string&, std::string&) {
        stopping = true;
        return true;
    };
    binding.stopping = [&] { return stopping; };
    platform::Application app(std::move(shell), std::move(binding));
    const auto frame = [&] {
        now += std::chrono::milliseconds(16);
        app.step(now, {true, "qa-window"});
    };
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter,
                        "https://example.test/movie.mkv"}).accepted);
    frame();
    for (auto key : {RemoteKey::Up, RemoteKey::Right, RemoteKey::Enter, RemoteKey::Down}) {
        REQUIRE(app.enqueue(key));
        frame();
    }
    REQUIRE(app.snapshot().state.route == "sources");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    frame();
    REQUIRE(app.hud());
    REQUIRE(app.enqueue(RemoteKey::Back));
    frame();
    REQUIRE_FALSE(app.snapshot().state.ui.hudVisible);
    REQUIRE(app.enqueue(RemoteKey::Back));
    frame();
    // main.cpp returns to Sources first, then publishes teardown completion.
    REQUIRE(stopping);
    REQUIRE_FALSE(session.stop(error, media::SessionOutcome::UserStop));
    stopping = false;
    app.setSourceStatus("Stop failed: " + error);
    frame();
    REQUIRE(session.snapshot().cleanup == media::CleanupResult::Failed);
    REQUIRE_FALSE(app.snapshot().playerOwnsSurface);
    REQUIRE_FALSE(session.snapshot().cleanupError.empty());
    std::string status;
    for (const auto& element : app.snapshot().state.elements)
        if (element.id == "sources-status") status = element.text;
    CAPTURE(session.snapshot().cleanupError);
    CAPTURE(status);
    CHECK(status.find(session.snapshot().cleanupError) != std::string::npos);
}
