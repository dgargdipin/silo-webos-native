#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Choose French mid-film. Load succeeds but Starfish rejects the first
/// French audio packet. Try the previously working English route once and
/// report the refusal, just as for a failed Load.
TEST_CASE("QA a French Feed error allows one English restoration") {
    using player::AudioSelectionState;
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    REQUIRE(inventory->streams.at(1).language == "eng");
    REQUIRE(inventory->streams.at(2).language == "fra");
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    io.publishSelectCompleted = true;
    // Submissions are English video/audio, then new video and French audio.
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
        .playingBeforePlayReturns = true, .failFeedAt = 3, .framePerAcceptedVideo = true});
    player::PlaybackCore core(io, {1, 1}, inventory, pipe,
                              {.clockNs = [&] { return clock.nowNs(); }});
    constexpr int64_t scene = 20'000'000'000;
    REQUIRE_MESSAGE(core.start({.startNs = scene}, error), error);
    REQUIRE(io.selection);
    REQUIRE(io.selection->audio == 1);
    const auto tick = [&] { core.tick(clock.advance(20'000'000)); };
    const auto supply = [&] {
        io.pushVideo(io.selection->video, scene);
        io.pushAudio(io.selection->audio, scene);
    };
    supply();
    tick();
    tick();
    REQUIRE(core.snapshot().hasVerifiedPosition);
    REQUIRE(core.snapshot().verifiedPositionNs == scene);
    REQUIRE(pipe.ledger().counts().accepted == 2);
    REQUIRE_MESSAGE(core.selectAudio(2, error), error);
    REQUIRE(io.selection->audio == 2);
    supply();
    tick();
    REQUIRE(pipe.ledger().counts().failed == 1);
    const auto failed = pipe.ledger().entries().back();
    REQUIRE(failed.outcome == testsupport::FeedOutcome::Failed);
    REQUIRE(failed.streamIndex == 2);
    bool suppliedRestore = false;
    for (int frame = 0; frame < 600 && core.snapshot().state != player::CoreState::Failed &&
                            core.audioSelection().state != AudioSelectionState::Refused; ++frame) {
        if (!suppliedRestore && io.selection->audio == 1) {
            REQUIRE(io.selection->startNs == scene);
            supply();
            suppliedRestore = true;
        }
        tick();
    }
    CAPTURE(failed.streamIndex);
    CAPTURE(io.selection->audio);
    CAPTURE(core.snapshot().error);
    CAPTURE(core.audioSelection().state == AudioSelectionState::Pending);
    CHECK(pipe.stats().loads == 3);
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.audioSelection().state == AudioSelectionState::Refused);
    CHECK(core.audioSelection().activeIndex == 1);
}
