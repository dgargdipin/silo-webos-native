#include <doctest.h>

#include <algorithm>
#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Watch a 25 fps download with the decoder fed to its normal horizon.
/// The producer keeps up with every picture. A small host queue alone
/// should not repeatedly pause the movie while the decoder has 1.5 s left.
TEST_CASE("QA a steady download with healthy decoder lead plays without refill pauses") {
    constexpr int64_t frame = 40'000'000;
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    io.perKindLanes = true;
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
                                               .playingBeforePlayReturns = true});
    auto movie = std::make_shared<player::OpenedMedia>();
    movie->durationNs = 600'000'000'000;
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    video.fpsRate = 25;
    video.fpsScale = 1;
    player::StreamInfo audio;
    audio.kind = player::StreamKind::Audio;
    audio.index = 1;
    audio.codecName = "opus";
    audio.channels = 2;
    audio.sampleRate = 48000;
    movie->streams = {video, audio};
    player::PlaybackCore core(io, {1, 1}, movie, pipe, {.clockNs = [&] { return clock.nowNs(); }});
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    const auto tick = [&] { core.tick(clock.advance(frame / 2)); };
    int64_t nextAudio = 0;
    const auto supply = [&](int picture) {
        io.pushVideo(0, picture * frame, 32 * 1024);
        while (nextAudio < (picture + 1) * frame) {
            io.pushAudio(1, nextAudio, 960);
            nextAudio += 60'000'000;
        }
    };
    // Two seconds up front, then one picture and matching audio every 40 ms.
    for (int i = 0; i < 50; ++i) supply(i);
    for (int i = 0; i < 6; ++i) tick();
    REQUIRE(pipe.stats().fedAudioPackets > 0);
    REQUIRE(pipe.stats().lastFedVideoPtsNs >= 1'500'000'000);
    const auto initialPlays = pipe.plays();
    int64_t minLead = pipe.stats().lastFedVideoPtsNs;
    int pictures = 0;
    for (int i = 0; i < 200; ++i) {
        if (i % 2 == 0) {
            supply(50 + i / 2);
            if (pipe.stats().playing) {
                pipe.schedule({clock.nowNs(), 1, player::CallbackEvent::FrameReady,
                               pictures++ * frame});
                REQUIRE(pipe.deliverDue() == 1);
            }
        }
        const auto holds = core.snapshot().underruns;
        tick();
        if (core.snapshot().underruns > holds) {
            pipe.schedule({clock.nowNs(), 1, player::CallbackEvent::Paused});
            REQUIRE(pipe.deliverDue() == 1);
        }
        const auto stats = pipe.stats();
        minLead = std::min(minLead, stats.lastFedVideoPtsNs - stats.presentationPtsNs);
    }
    CAPTURE(pictures);
    CAPTURE(minLead);
    CAPTURE(core.snapshot().bufferedVideoBytes);
    CAPTURE(pipe.plays() - initialPlays);
    CAPTURE(core.snapshot().underruns);
    REQUIRE(minLead >= 1'500'000'000);
    CHECK(core.snapshot().underruns == 0);
    CHECK(pipe.plays() == initialPlays);
}
