#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Pick Act One just before it starts. Its chapter marker lies between
/// two pictures at 25 fps. The new segment crosses the marker and keeps
/// advancing, but no frame can get closer than the one before the jump.
TEST_CASE("QA a chapter between pictures cannot time out while the movie advances") {
    constexpr int64_t ms = 1'000'000;
    constexpr int64_t chapter = 60'000 * ms;
    constexpr int64_t before = chapter - 10 * ms;
    constexpr int64_t frame = 40 * ms;
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
        .playingBeforePlayReturns = true, .framePerAcceptedVideo = true});
    auto movie = std::make_shared<player::OpenedMedia>();
    movie->durationNs = 180'000 * ms;
    movie->chapters = {{0, chapter, "Intro"}, {chapter, movie->durationNs, "Act One"}};
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    video.fpsRate = 25;
    video.fpsScale = 1;
    movie->streams.push_back(video);
    player::PlaybackCore core(io, {1, 1}, movie, pipe, {.clockNs = [&] { return clock.nowNs(); }});
    std::string error;
    REQUIRE_MESSAGE(core.start({.startNs = before - frame}, error), error);
    const auto picture = [&](int64_t pts) {
        io.pushVideo(0, pts);
        core.tick(clock.advance(frame / 2));
        core.tick(clock.advance(frame / 2));
    };
    picture(before - frame);
    picture(before);
    REQUIRE(core.snapshot().hasVerifiedPosition);
    REQUIRE(core.snapshot().verifiedPositionNs == before);
    // Ignoring this tiny jump is fine. If admitted, the first picture
    // displayed after the seek is 30 ms into Act One.
    core.seek(movie->chapters[1].startNs, error);
    for (int i = 1; i <= 275 && core.snapshot().state != player::CoreState::Failed; ++i)
        picture(before + i * frame);
    const auto& result = core.snapshot();
    CAPTURE(before);
    CAPTURE(io.seeks);
    CAPTURE(result.requestedStartNs);
    CAPTURE(result.presentationNs);
    CAPTURE(result.error);
    CHECK(result.state == player::CoreState::Playing);
    CHECK(result.hasVerifiedPosition);
    CHECK(result.verifiedPositionNs > chapter);
}
