#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// A 25 fps download buffers briefly, then the connection recovers. At
/// 32 KiB per picture the whole 256-packet queue holds over ten seconds
/// of video. The viewer should not time out waiting for an impossible 48 MiB.
TEST_CASE("QA a full video queue can restart a modest bitrate download") {
    constexpr int64_t frame = 40'000'000;
    constexpr size_t bytes = 32 * 1024;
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
    movie->streams.push_back(video);
    player::StreamInfo audio;
    audio.kind = player::StreamKind::Audio;
    audio.index = 1;
    audio.codecName = "opus";
    audio.channels = 2;
    audio.sampleRate = 48000;
    movie->streams.push_back(audio);
    player::PlaybackCore core(io, {1, 1}, movie, pipe, {.clockNs = [&] { return clock.nowNs(); }});
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    const auto tick = [&] { core.tick(clock.advance(20'000'000)); };
    int next = 0;
    int64_t audioPts = 0;
    const auto supply = [&] {
        io.pushVideo(0, next++ * frame, bytes);
        while (audioPts < next * frame) {
            io.pushAudio(1, audioPts, 960);
            audioPts += 60'000'000; // ScriptedMediaIo's Opus packet duration
        }
    };
    // First deliver one second, then let the decoder consume that lead.
    for (int i = 0; i < 25; ++i) supply();
    for (int i = 0; i < 4; ++i) tick();
    REQUIRE(pipe.stats().lastFedVideoPtsNs == 24 * frame);
    REQUIRE(pipe.stats().fedAudioPackets > 0);
    const int plays = pipe.plays();
    for (int i = 0; i < 25; ++i) {
        pipe.schedule({clock.nowNs(), 1, player::CallbackEvent::FrameReady, i * frame});
        REQUIRE(pipe.deliverDue() == 1);
        tick();
        if (core.snapshot().holdReason == player::HoldReason::Refilling) break;
        tick();
    }
    // With no further transfers missing, keep the producer ready to supply
    // packets until the core admits playback again or ends the attempt.
    const auto lead = pipe.stats().lastFedVideoPtsNs - pipe.stats().presentationPtsNs;
    const auto fed = core.snapshot().fedVideo;
    for (int i = 0; i < 1050 && core.snapshot().state != player::CoreState::Failed; ++i) {
        while (io.packetCount() < 32) supply();
        tick();
        if (core.snapshot().fedVideo > fed) break;
    }
    const auto& result = core.snapshot();
    CAPTURE(lead);
    CAPTURE(result.bufferedVideoBytes);
    CAPTURE(result.bufferedVideoBytes / bytes);
    CAPTURE(io.packetCount());
    CAPTURE(pipe.plays() - plays);
    CAPTURE(result.error);
    CAPTURE(std::string(player::terminalReasonName(result.terminalReason)));
    CHECK(result.fedVideo > fed);
}
