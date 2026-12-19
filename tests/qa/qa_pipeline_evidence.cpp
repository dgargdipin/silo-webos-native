#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/player_session.hpp"
#include "platform/playback_evidence.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
std::shared_ptr<player::OpenedMedia> dualAudioMovie() {
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    return inventory;
}
constexpr testsupport::ScriptedPipelineBehavior callbacks{
    .inlineLoadCompleted = 1, .playingBeforePlayReturns = true, .framePerAcceptedVideo = true};
} // namespace

/// Start an Ether original that freezes on its first picture. PLAYING and a
/// single frame at zero cannot demonstrate advancing playback. Check the
/// published claim again once another picture actually moves the clock.
TEST_CASE("QA Ether withholds the playing claim on a frozen opening frame") {
    using namespace std::chrono;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    testsupport::ScriptedMediaIo io;
    io.inventory = dualAudioMovie();
    io.inventory->directPlayBytesVerified = true;
    media::DirectPlayBinding grant;
    grant.revision = 1;
    grant.scopeKey = "ether|server|account|profile";
    grant.itemId = "movie";
    grant.selection = "explicit";
    grant.fileId = "9001";
    grant.editionId = "original";
    grant.representationId = "qa-rep";
    grant.byteLength = 10000000;
    grant.strongEtag = "\"qa-rep\"";
    grant.grantGeneration = 1;
    grant.mediaUrl = "https://cdn.test/movie.mkv?sig=QA_GRANT";
    media::PlaybackRequest req;
    req.source.uri = grant.mediaUrl;
    req.source.directPlay = grant;
    media::PlayerSession session(io, std::make_unique<testsupport::ScriptedPipeline>(clock, callbacks));
    std::string error;
    REQUIRE_MESSAGE(session.open(req, error), error);
    const auto tick = [&] { session.tick(clock.advance(20'000'000)); };
    const auto evidence = [&] {
        return nlohmann::json::parse(platform::playbackEvidenceJson(
            session.snapshot(), session.route(), session.pipelineStats(), {})).at("directPlay");
    };
    tick();
    REQUIRE(io.selection);
    REQUIRE(session.snapshot().directPlay.bytesVerified);
    REQUIRE(evidence().at("claim").is_null());
    io.pushVideo(io.selection->video, 0);
    for (int i = 0; i < 50; ++i) tick();
    REQUIRE(session.snapshot().playingObserved);
    REQUIRE(session.pipelineStats().frameReady == 1);
    REQUIRE(session.snapshot().hasObservedPosition);
    REQUIRE(session.snapshot().observedPositionNs == 0);
    const auto frozen = evidence();
    CAPTURE(session.pipelineStats().frameReady);
    CAPTURE(session.snapshot().observedPositionNs);
    CAPTURE(frozen.at("stage").dump());
    CAPTURE(frozen.at("claim").dump());
    CHECK_FALSE(frozen.at("playing").get<bool>());
    CHECK(frozen.at("claim").is_null());

    io.pushVideo(io.selection->video, 40'000'000);
    tick();
    tick();
    REQUIRE(session.snapshot().observedPositionNs == 40'000'000);
    CHECK(evidence().at("playing").get<bool>());
    REQUIRE_MESSAGE(session.stop(error), error);
}

/// French fails with a single decoder error. The player reloads English
/// successfully. That previous error must not kill the fresh restoration.
TEST_CASE("QA a French decoder error cannot also fail the English reload") {
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    io.publishSelectCompleted = true;
    testsupport::ScriptedPipeline pipe(clock, callbacks);
    player::PlaybackCore core(io, {1, 1}, dualAudioMovie(), pipe,
                              {.clockNs = [&] { return clock.nowNs(); }});
    const auto tick = [&] { core.tick(clock.advance(20'000'000)); };
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    REQUIRE(io.selection);
    REQUIRE(io.selection->audio == 1);
    const int video = io.selection->video;
    io.pushVideo(video, 0);
    io.pushAudio(1, 0);
    tick();
    tick();
    REQUIRE(core.snapshot().hasVerifiedPosition);
    REQUIRE_MESSAGE(core.selectAudio(2, error), error);
    REQUIRE(io.selection->audio == 2);
    tick();
    io.pushVideo(video, 0);
    io.pushAudio(2, 0);
    tick();
    REQUIRE(core.audioSelection().state == player::AudioSelectionState::Pending);
    pipe.schedule({clock.nowNs(), 1, player::CallbackEvent::StrError, 0, "French decode failed"});
    REQUIRE(pipe.deliverDue() == 1);
    tick();
    REQUIRE(core.audioSelection().state == player::AudioSelectionState::Restoring);
    REQUIRE(pipe.stats().loads == 3);
    REQUIRE(pipe.stats().playingObserved);
    REQUIRE(io.selection->audio == 1);
    io.pushVideo(video, 0);
    io.pushAudio(1, 0);
    for (int i = 0; i < 5; ++i) tick();
    CAPTURE(pipe.stats().loads);
    CAPTURE(pipe.stats().errors);
    CAPTURE(core.snapshot().error);
    CHECK(core.audioSelection().activeIndex == 1);
    CHECK(core.snapshot().state == player::CoreState::Playing);
}
