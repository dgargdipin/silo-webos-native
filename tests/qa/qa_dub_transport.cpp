#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
using player::AudioSelectionState;
using player::CallbackEvent;
using player::CoreState;
constexpr int64_t scene = 20'000'000'000;

struct DubTransport {
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline pipe{clock, {.inlineLoadCompleted = 1,
                                             .framePerAcceptedVideo = true}};
    std::shared_ptr<player::OpenedMedia> film = std::make_shared<player::OpenedMedia>();
    player::PlaybackCore core{io, {1, 1}, film, pipe, {.clockNs = [&] { return clock.nowNs(); }}};
    std::string error;

    void callback(CallbackEvent event) {
        pipe.schedule({clock.nowNs(), 1, event});
        REQUIRE(pipe.deliverDue() == 1);
    }
    void tick() { core.tick(clock.advance(20'000'000)); }
    void picture(int64_t pts, bool withAudio = true) {
        io.pushVideo(io.selection->video, pts);
        if (withAudio) io.pushAudio(io.selection->audio, pts);
        tick();
        tick();
    }
    void start() {
        player::Demuxer fixture;
        REQUIRE_MESSAGE(fixture.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
        film->streams = fixture.streams();
        film->durationNs = fixture.durationNs();
        REQUIRE(film->streams.at(1).language == "eng");
        REQUIRE(film->streams.at(2).language == "fra");
        io.publishSelectCompleted = true;
        REQUIRE_MESSAGE(core.start({.startNs = scene}, error), error);
        REQUIRE(io.selection);
        REQUIRE(io.selection->audio == 1);
        callback(CallbackEvent::Playing);
        picture(scene);
        REQUIRE(core.snapshot().hasVerifiedPosition);
        REQUIRE(core.snapshot().verifiedPositionNs == scene);
    }
};
} // namespace

/// Pause at 20 s, choose French, then press Play once. The French track
/// has a gap longer than the switch budget. Restoring English should honour
/// the latest Play command without requiring a second trip to the controls.
TEST_CASE("QA Play during a paused dub change survives rollback to English") {
    DubTransport movie;
    movie.start();
    REQUIRE_MESSAGE(movie.core.pause(movie.error), movie.error);
    movie.callback(CallbackEvent::Paused);
    REQUIRE_MESSAGE(movie.core.selectAudio(2, movie.error), movie.error);
    REQUIRE(movie.io.selection->audio == 2);
    movie.callback(CallbackEvent::Playing);
    movie.callback(CallbackEvent::Paused);
    movie.tick();
    REQUIRE(movie.core.snapshot().state == CoreState::Paused);
    REQUIRE_MESSAGE(movie.core.resume(movie.error), movie.error);
    movie.callback(CallbackEvent::Playing);
    for (int i = 0; i < 300 && movie.io.selection->audio == 2; ++i)
        movie.picture(scene + i * 40'000'000LL, false);
    REQUIRE(movie.pipe.stats().loads == 3);
    REQUIRE(movie.io.selection->audio == 1);
    REQUIRE(movie.io.selection->startNs == scene);
    movie.callback(CallbackEvent::Playing);
    movie.picture(scene);
    for (int i = 0; i < 50; ++i) movie.tick();
    const auto& choice = movie.core.audioSelection();
    CAPTURE(choice.reason);
    CAPTURE(movie.io.packetCount());
    CAPTURE(movie.core.snapshot().state == CoreState::Paused);
    CAPTURE(choice.state == AudioSelectionState::Restoring);
    CHECK(movie.core.snapshot().state == CoreState::Playing);
    CHECK(choice.state == AudioSelectionState::Refused);
    CHECK(choice.activeIndex == 1);
}

/// Change to French during playback. The fresh decoder accepts Play and
/// produces two preroll pictures before its PLAYING callback. Neither is
/// a verified checkpoint until the replacement transport is observed.
TEST_CASE("QA a dub reload cannot verify progress using the previous PLAYING") {
    DubTransport movie;
    movie.start();
    REQUIRE_MESSAGE(movie.core.selectAudio(2, movie.error), movie.error);
    REQUIRE(movie.io.selection->audio == 2);
    REQUIRE(movie.pipe.stats().loads == 2);
    REQUIRE(movie.pipe.stats().playAccepted);
    movie.picture(scene);
    movie.picture(scene + 40'000'000);
    const auto before = movie.core.snapshot();
    const auto stats = movie.pipe.stats();
    REQUIRE_FALSE(stats.playingObserved);
    CAPTURE(stats.playingCallbacks);
    CAPTURE(stats.playingObserved);
    CAPTURE(before.playingObserved);
    CAPTURE(before.verifiedPositionNs);
    CHECK_FALSE(before.hasVerifiedPosition);
    movie.callback(CallbackEvent::Playing);
    movie.picture(scene + 80'000'000);
    REQUIRE(movie.pipe.stats().playingObserved);
    CHECK(movie.core.snapshot().hasVerifiedPosition);
    CHECK(movie.core.snapshot().verifiedPositionNs == scene + 80'000'000);
}
