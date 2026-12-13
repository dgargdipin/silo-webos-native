#include <doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

// The QA target omits chapter_navigation.cpp. Exercise the same lookup the
// chapter list uses without changing the production build.
#include "player/chapter_navigation.cpp"

namespace {
constexpr int64_t second = 1'000'000'000;

// Model the I/O thread completing a cached seek before the caller finishes
// flushing Starfish. The normal double publishes the acknowledgement and
// stamps the packet with the key it actually received from PlaybackCore.
struct CachedSeek : player::MediaIo {
    testsupport::ScriptedMediaIo io;

    bool open(player::AttemptKey key, std::string uri) override {
        return io.open(key, std::move(uri));
    }
    bool prepare(player::AttemptKey key, player::IoSelection selection) override {
        return io.prepare(key, selection);
    }
    bool select(player::AttemptKey key, player::IoSelection selection) override {
        return io.select(key, selection);
    }
    bool seek(player::AttemptKey key, int64_t target) override {
        if (!io.seek(key, target)) return false;
        io.pushVideo(io.selection->video, target);
        return true;
    }
    std::optional<player::IoEvent> pollControl() override { return io.pollControl(); }
    std::optional<player::IoPacket> pollPacket(player::StreamKind kind) override {
        return io.pollPacket(kind);
    }
    void cancel(player::AttemptKey key) noexcept override { io.cancel(key); }
    void close(player::AttemptKey key) noexcept override { io.close(key); }
};
} // namespace

/// The viewer skips a one-minute intro on an MKV with nanosecond chapter timestamps.
TEST_CASE("QA Matroska chapter selection skips the full minute of credits") {
    const auto chapters = player::loadChapters({
        {1, 1'000'000'000, 0, 60 * second, "Credits"},
        {1, 1'000'000'000, 60 * second, 180 * second, "Act One"},
    });
    player::ChapterNavigation menu(chapters, 180 * second);
    REQUIRE(menu.count() == 2);
    CAPTURE(menu.entries()[1].label);
    CHECK(menu.jumpTarget(1) == 60 * second);
}

/// A jump to a cached scene returns its keyframe immediately. Losing that
/// packet leaves the decoder without a picture until the next keyframe.
TEST_CASE("QA a cached seek keeps the first keyframe of the new segment") {
    CachedSeek source;
    testsupport::VirtualClock clock;
    testsupport::ScriptedPipeline pipeline(clock, {.inlineLoadCompleted = 1,
        .playingBeforePlayReturns = true, .framePerAcceptedVideo = true});
    auto media = std::make_shared<player::OpenedMedia>();
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    media->streams.push_back(video);
    player::PlaybackCore core(source, {1, 1}, media, pipeline,
                              {.clockNs = [&] { return clock.nowNs(); }});
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    source.io.pushVideo(0, 0);
    const auto tick = [&] { core.tick(clock.advance(20'000'000)); };
    tick();
    tick();
    REQUIRE(core.snapshot().fedVideo == 1);
    REQUIRE(core.snapshot().firstFrameSeen);
    REQUIRE(source.io.packetCount() == 0);
    REQUIRE_MESSAGE(core.seek(30 * second, error), error);
    REQUIRE(source.io.lastKey.segment == 2);
    for (int i = 0; i < 50 && !core.snapshot().hasLanding; ++i) tick();
    const auto& result = core.snapshot();
    CAPTURE(source.io.lastSequence());
    CAPTURE(result.segment);
    CAPTURE(result.stale);
    CAPTURE(pipeline.stats().lastFedVideoPtsNs);
    CHECK(result.fedVideo == 2);
    CHECK(result.hasLanding);
}
