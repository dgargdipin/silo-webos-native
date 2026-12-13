#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
constexpr int64_t ms = 1'000'000;

struct Clip {
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline pipeline;
    player::PlaybackCore core;

    static std::shared_ptr<player::OpenedMedia> inventory(bool withAudio) {
        auto media = std::make_shared<player::OpenedMedia>();
        player::StreamInfo video;
        video.kind = player::StreamKind::Video;
        video.index = 0;
        video.codecName = "h264";
        video.width = 1920;
        video.height = 1080;
        video.fpsRate = 25;
        video.fpsScale = 1;
        media->streams.push_back(video);
        if (withAudio) {
            player::StreamInfo audio;
            audio.kind = player::StreamKind::Audio;
            audio.index = 1;
            audio.codecName = "opus";
            audio.channels = 2;
            audio.sampleRate = 48000;
            media->streams.push_back(audio);
        }
        return media;
    }

    explicit Clip(bool inlinePlaying = true, bool withAudio = false)
        : pipeline(clock, {.inlineLoadCompleted = 1, .inlineEndOfStreams = 1,
                           .playingBeforePlayReturns = inlinePlaying, .framePerAcceptedVideo = true}),
          core(io, {1, 1}, inventory(withAudio), pipeline, {.clockNs = [this] { return clock.nowNs(); }}) {}

    void start() {
        std::string error;
        REQUIRE_MESSAGE(core.start({}, error), error);
    }

    void tick() { core.tick(clock.advance(20 * ms)); }
};
} // namespace

/// A viewer starts a movie on a TV that accepts Play and waits for compressed
/// data before raising PLAYING. The first Feed must be possible in that order.
TEST_CASE("QA startup can reach PLAYING when the callback needs the first Feed") {
    Clip clip(false);
    clip.start();
    REQUIRE(clip.pipeline.stats().playAccepted);
    REQUIRE_FALSE(clip.pipeline.stats().playingObserved);
    clip.io.pushVideo(0, 0);
    for (int i = 0; i < 600 && !clip.core.snapshot().fedVideo; ++i) clip.tick();
    CHECK_FALSE(clip.core.snapshot().playingObserved);
    if (clip.core.snapshot().fedVideo) {
        clip.pipeline.schedule({clip.clock.nowNs(), 1, player::CallbackEvent::Playing, 0, {}});
        REQUIRE(clip.pipeline.deliverDue() == 1);
        clip.tick();
    }
    const auto& result = clip.core.snapshot();
    CAPTURE(clip.pipeline.plays());
    CAPTURE(clip.io.packetCount());
    CAPTURE(result.fedVideo);
    CAPTURE(result.error);
    CHECK(result.state == player::CoreState::Playing);
    CHECK(result.firstFrameSeen);
}

/// A clip ends with music continuing for two seconds after the final picture.
/// There is no new video timestamp to advance the audio feed horizon.
TEST_CASE("QA a two second music tail drains after the last video frame") {
    Clip clip(true, true);
    clip.start();
    // 25 fps video for 3 seconds, 60 ms Opus packets for 5.04 seconds.
    for (int t = 0; t < 5040; t += 20) {
        if (t < 3000 && t % 40 == 0) clip.io.pushVideo(0, t * ms);
        if (t % 60 == 0) clip.io.pushAudio(1, t * ms);
    }
    bool eof = false;
    for (int i = 0; i < 1000; ++i) {
        if (!eof && clip.io.packetCount() == 0) {
            clip.io.publishEndOfInput(clip.io.lastSequence());
            eof = true;
        }
        clip.tick();
        if (clip.core.snapshot().state == player::CoreState::Done ||
            clip.core.snapshot().state == player::CoreState::Failed) break;
    }
    const auto& result = clip.core.snapshot();
    REQUIRE(eof);
    REQUIRE(result.fedVideo == 75);
    CAPTURE(result.presentationNs);
    CAPTURE(result.eosRequested);
    CAPTURE(result.error);
    CHECK(result.fedAudio == 84);
    CHECK(result.state == player::CoreState::Done);
}

/// The viewer selects the same chapter twice while its first frame is still
/// displayed. A repeat jump must not kill playback as new frames advance.
TEST_CASE("QA repeating a chapter jump at its exact start cannot time out") {
    Clip clip;
    clip.start();
    clip.io.pushVideo(0, 0);
    clip.tick();
    clip.tick();
    constexpr int64_t chapter = 60'000 * ms;
    std::string error;
    REQUIRE_MESSAGE(clip.core.seek(chapter, error), error);
    clip.io.pushVideo(0, chapter);
    clip.tick();
    clip.tick();
    REQUIRE(clip.core.snapshot().hasLanding);
    REQUIRE(clip.core.snapshot().verifiedPositionNs == chapter);

    // Refusing a redundant jump or treating it as a no-op is also fine.
    clip.core.seek(chapter, error);
    for (int i = 0; i < 275; ++i) {
        clip.io.pushVideo(0, chapter + i * 40 * ms);
        clip.tick();
        clip.tick();
        if (clip.core.snapshot().state == player::CoreState::Failed) break;
    }
    const auto& result = clip.core.snapshot();
    CAPTURE(clip.io.seeks);
    CAPTURE(result.requestedStartNs);
    CAPTURE(result.presentationNs);
    CAPTURE(result.error);
    CHECK(result.state == player::CoreState::Playing);
    CHECK(result.hasVerifiedPosition);
}
