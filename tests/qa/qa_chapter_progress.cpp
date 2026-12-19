#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "media/player_session.hpp"
#include "platform/application.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Jump from the middle of a film to its credits. The first picture lands
/// but freezes there. Back before any further progress must not retire the
/// existing resume point on the strength of that one picture.
TEST_CASE("QA a frozen credits chapter cannot qualify the film as watched") {
    using namespace std::chrono;
    constexpr int64_t second = 1'000'000'000;
    constexpr int64_t credits = 96 * second;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    testsupport::ScriptedMediaIo io;
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->identityStrength = media::IdentityStrength::Verified;
    io.inventory->resourceIdentity = "qa-short-film";
    io.inventory->durationNs = 100 * second;
    io.inventory->chapters = {{0, credits, "Film"}, {credits, 100 * second, "Credits"}};
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    video.fpsRate = 25;
    video.fpsScale = 1;
    io.inventory->streams.push_back(video);
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .playingBeforePlayReturns = true, .framePerAcceptedVideo = true});
    media::PlayerSession session(io, std::move(pipeline));
    media::PlaybackRequest req;
    req.source.uri = "https://cdn.test/short.mkv";
    req.startPositionNs = 40 * second;
    std::string error;
    REQUIRE_MESSAGE(session.open(req, error), error);
    const auto tick = [&] { session.tick(clock.advance(20'000'000)); };
    tick();
    REQUIRE(io.selection);
    io.pushVideo(0, 40 * second);
    tick();
    tick();
    io.pushVideo(0, 40 * second + 40'000'000);
    tick();
    tick();
    REQUIRE(session.snapshot().positionVerified);
    REQUIRE(session.snapshot().positionNs == 40 * second + 40'000'000);
    REQUIRE(session.seekChapter(1));
    REQUIRE(io.seekTargetNs == credits);
    const auto before = session.pipelineStats().frameReady;
    io.pushVideo(0, credits);
    for (int i = 0; i < 50; ++i) tick();
    REQUIRE(session.snapshot().hasLanding);
    REQUIRE(session.snapshot().landingNs == credits);
    REQUIRE(session.pipelineStats().frameReady == before + 1);
    REQUIRE(session.inventory()->identityStrength == media::IdentityStrength::Verified);
    REQUIRE_MESSAGE(session.stop(error), error);
    const auto stopped = session.snapshot();
    REQUIRE(stopped.outcome == media::SessionOutcome::UserStop);
    REQUIRE(stopped.terminalReason == player::TerminalReason::None);
    // Apply the same position and retirement checks as main.cpp::saveProgress
    // after a successful stop. No library file is written by this test.
    const bool retire = stopped.hasPosition && stopped.positionVerified &&
        platform::Application::shouldRetireProgress(stopped.positionNs, stopped.durationNs, false);
    CAPTURE(stopped.landingNs);
    CAPTURE(stopped.observedPositionNs);
    CAPTURE(stopped.positionVerified);
    CAPTURE(session.pipelineStats().frameReady - before);
    CHECK_FALSE(retire);
}
