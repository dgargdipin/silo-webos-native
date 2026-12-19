#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "media/player_session.hpp"
#include "platform/application.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Open a TrueHD remux with an AC3 compatibility track from Sources. The
/// viewer must get to decide before AC3 plays or the probed file is closed.
TEST_CASE("QA Play keeps a required audio choice open for the remote") {
    using ui::RemoteKey;
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/spike-truehd.mkv", error), error);
    testsupport::ScriptedMediaIo io;
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->streams = movie.streams();
    io.inventory->durationNs = movie.durationNs();
    player::StreamInfo ac3;
    ac3.kind = player::StreamKind::Audio;
    ac3.index = static_cast<int>(io.inventory->streams.size());
    ac3.codecName = "ac3";
    ac3.channels = 6;
    ac3.sampleRate = 48000;
    io.inventory->streams.push_back(ac3);
    REQUIRE(player::planPlaybackRoute(io.inventory->streams, io.inventory->durationNs,
                                      ac3.index).playable());

    testsupport::VirtualClock clock;
    media::PlayerSession session(io, std::make_unique<testsupport::ScriptedPipeline>(clock),
                                 {.awaitStartDecision = true});
    platform::PlayerBinding binding;
    binding.open = [&](const auto& uri, const auto& window, auto& why) {
        media::PlaybackRequest req;
        req.source.uri = uri;
        req.windowId = window;
        REQUIRE_MESSAGE(session.open(req, why), why);
        return platform::PlayerBinding::OpenState::Probing;
    };
    std::string decision;
    binding.poll = [&](auto&) {
        session.tick(clock.advance(16'000'000));
        REQUIRE(session.snapshot().phase == media::SessionPhase::AwaitingStartDecision);
        REQUIRE(session.snapshot().disposition == player::RouteDisposition::AudioChoiceRequired);
        decision = session.snapshot().error;
        return platform::PlayerBinding::OpenState::AwaitingStartDecision;
    };
    binding.probe = [&] {
        platform::ProbeFacts facts;
        facts.streams = session.inventory()->streams;
        facts.audioChoiceRequired =
            session.snapshot().disposition == player::RouteDisposition::AudioChoiceRequired;
        return facts;
    };
    // main.cpp forwards the start position and chosen audio route (or -1 for
    // the planned route) with no implicit track override.
    binding.start = [&](int64_t start, int audioIndex, std::string& why) {
        if (session.continueOpen(start, audioIndex)) return true;
        why = "the session refused the start";
        return false;
    };
    binding.stop = [&](const auto&, auto& why) {
        return session.stop(why, media::SessionOutcome::UserStop);
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    binding.active = [&] { return session.snapshot().phase != media::SessionPhase::Terminal; };
    binding.playingObserved = [&] { return session.snapshot().playingObserved; };
    ui::FrameTime now{};
    platform::Application app(std::make_unique<platform::ShellRuntime>(now), std::move(binding));
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter,
                        "https://cdn.test/remux.mkv"}).accepted);
    now += std::chrono::milliseconds(16);
    app.step(now, {true, "qa-window"});
    REQUIRE(app.submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter,
                        "https://cdn.test/remux.mkv"}).accepted);
    for (int i = 0; i < 2; ++i) {
        now += std::chrono::milliseconds(16);
        app.step(now, {true, "qa-window"});
    }
    REQUIRE_FALSE(decision.empty());
    std::string status;
    for (const auto& element : app.snapshot().state.elements)
        if (element.id == "sources-status") status = element.text;
    CAPTURE(decision);
    CAPTURE(status);
    CAPTURE(app.snapshot().state.route);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(io.prepares == 0);
    CHECK(io.closes == 0);
    CHECK(app.snapshot().playerOwnsSurface);
}

/// Select French, then try to go back to English while the producer is
/// still switching. A refused second choice cannot be reported as applied.
TEST_CASE("QA a second language request cannot take credit for the first switch") {
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    int english = -1, french = -1;
    for (const auto& stream : inventory->streams) {
        if (stream.kind != player::StreamKind::Audio) continue;
        if (stream.language == "eng") english = stream.index;
        if (stream.language == "fra") french = stream.index;
    }
    REQUIRE(english >= 0);
    REQUIRE(french >= 0);
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
                                               .playingBeforePlayReturns = true,
                                               .framePerAcceptedVideo = true});
    player::PlaybackCore core(io, {1, 1}, inventory, pipe, {.clockNs = [&] { return clock.nowNs(); }});
    const auto tick = [&] { core.tick(clock.advance(16'000'000)); };
    REQUIRE_MESSAGE(core.start({}, error), error);
    REQUIRE(io.selection.has_value());
    REQUIRE(io.selection->audio == english);
    const int video = io.selection->video;
    io.pushVideo(video, 0);
    tick();
    tick();
    REQUIRE(core.snapshot().hasVerifiedPosition);
    REQUIRE_MESSAGE(core.selectAudio(french, error), error);
    REQUIRE(core.audioSelection().state == player::AudioSelectionState::Pending);
    REQUIRE_FALSE(core.selectAudio(english, error));
    REQUIRE(io.selects == 1);
    REQUIRE(io.selection->audio == french);
    io.completeSelect();
    tick();
    // A switch now repositions the reader through prepare on reload.
    REQUIRE(io.prepares == 2);
    REQUIRE(io.selection->startNs == 0);
    io.pushVideo(video, io.selection->startNs);
    io.pushAudio(french, io.selection->startNs);
    for (int frame = 0; frame < 4; ++frame) tick();
    const auto& result = core.audioSelection();
    REQUIRE(core.route().audio.streamIndex == french);
    CAPTURE(error);
    CAPTURE(result.reason);
    CAPTURE(result.activeIndex);
    CAPTURE(result.state == player::AudioSelectionState::Applied);
    if (result.state == player::AudioSelectionState::Applied)
        CHECK(result.requestedIndex == result.activeIndex);
    CHECK(result.activeIndex == french);
}
