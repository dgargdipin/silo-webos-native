#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "media/player_session.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
constexpr int64_t ms = 1'000'000;
constexpr int64_t frame = 40 * ms;
constexpr int64_t act = 60'000 * ms;

struct Screening {
    testsupport::VirtualClock clock{std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count()};
    testsupport::ScriptedMediaIo io;
    media::PlayerSession session{io, std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .playingBeforePlayReturns = true, .framePerAcceptedVideo = true})};

    void open(int64_t start) {
        io.inventory = std::make_shared<player::OpenedMedia>();
        auto& film = *io.inventory;
        film.durationNs = 180'000 * ms;
        film.chapters = {{0, act, "Opening"}, {act, film.durationNs, "Act One"}};
        player::StreamInfo video;
        video.index = 0;
        video.kind = player::StreamKind::Video;
        video.codecName = "h264";
        video.width = 1920;
        video.height = 1080;
        video.fpsRate = 25;
        video.fpsScale = 1;
        film.streams.push_back(video);
        film.directPlayBytesVerified = true;
        media::DirectPlayBinding grant;
        grant.revision = 1;
        grant.scopeKey = "ether|server|family|viewer";
        grant.itemId = "movie";
        grant.selection = "explicit";
        grant.fileId = "9001";
        grant.editionId = "theatrical";
        grant.representationId = "original";
        grant.byteLength = 100000000;
        grant.strongEtag = "\"qa-film\"";
        grant.grantGeneration = 1;
        grant.mediaUrl = "https://cdn.test/movie.mkv?sig=QA_ONLY";
        media::PlaybackRequest req;
        req.source.uri = grant.mediaUrl;
        req.source.directPlay = grant;
        req.startPositionNs = start;
        std::string error;
        REQUIRE_MESSAGE(session.open(req, error), error);
        tick();
        REQUIRE(io.selection);
        REQUIRE(session.snapshot().directPlay.bytesVerified);
    }

    void tick() { session.tick(clock.advance(frame / 2)); }
    void picture(int64_t pts) {
        io.pushVideo(0, pts);
        tick();
        tick();
    }
};
} // namespace

/// An Ether movie freezes on the first frame. Skip ten seconds and get
/// just one more frozen picture. The jump itself is no proof of motion.
TEST_CASE("QA a frozen Ether skip cannot count as advancing playback") {
    Screening movie;
    movie.open(0);
    movie.picture(0);
    const auto before = movie.session.snapshot();
    REQUIRE(before.playingObserved);
    REQUIRE(before.hasObservedPosition);
    REQUIRE_FALSE(before.directPlay.originalFileClaim);
    REQUIRE(movie.session.seekToNs(10'000 * ms));
    const auto waiting = movie.session.snapshot();
    REQUIRE(waiting.segment != before.segment);
    REQUIRE_FALSE(movie.session.pipelineStats().hasPresentationPts);
    movie.picture(10'000 * ms);
    for (int i = 0; i < 50; ++i) movie.tick();
    const auto frozen = movie.session.snapshot();
    REQUIRE(frozen.hasLanding);
    REQUIRE(frozen.landingNs == 10'000 * ms);
    REQUIRE(movie.session.pipelineStats().frameReady == 2);
    CAPTURE(waiting.segment);
    CAPTURE(waiting.observedPositionNs);
    CAPTURE(frozen.landingNs);
    CAPTURE(frozen.directPlay.claim);
    CHECK_FALSE(waiting.hasObservedPosition);
    CHECK_FALSE(waiting.positionVerified);
    CHECK(frozen.hasObservedPosition);
    CHECK(frozen.observedPositionNs == frozen.landingNs);
    CHECK_FALSE(frozen.positionVerified);
    CHECK_FALSE(frozen.directPlay.originalFileClaim);
    movie.picture(10'000 * ms + frame);
    const auto advancing = movie.session.snapshot();
    CHECK(advancing.segment == frozen.segment);
    CHECK(advancing.positionVerified);
    CHECK(advancing.positionNs == 10'000 * ms + frame);
    CHECK(advancing.directPlay.originalFileClaim);
}

/// Press Prev ch as the first frame of Act One appears 10 ms after the
/// marker. Replaying that frame and advancing normally must not time out.
TEST_CASE("QA Prev ch on the first picture of an act keeps playing") {
    const int64_t first = act + 10 * ms;
    for (int extraFrames : {5, 0}) {
        Screening movie;
        movie.open(first - frame);
        movie.picture(first - frame);
        for (int i = 0; i <= extraFrames; ++i) movie.picture(first + i * frame);
        const auto position = movie.session.snapshot().positionNs;
        REQUIRE(position == first + extraFrames * frame);
        player::ChapterNavigation chapters(movie.io.inventory->chapters,
                                            movie.io.inventory->durationNs);
        const int index = chapters.prevIndex(position);
        REQUIRE(chapters.jumpTarget(index) == act);
        const auto before = movie.session.snapshot();
        REQUIRE(movie.session.seekChapter(index));
        REQUIRE(movie.io.seeks == 1);
        REQUIRE(movie.io.seekTargetNs == act);
        REQUIRE(movie.session.snapshot().segment != before.segment);
        REQUIRE_FALSE(movie.session.snapshot().hasLanding);

        movie.picture(first);
        const auto replayed = movie.session.snapshot();
        REQUIRE(replayed.hasLanding);
        CHECK(replayed.landingTargetNs == act);
        CHECK(replayed.landingNs == first);
        CHECK_FALSE(replayed.positionVerified);
        CHECK_FALSE(replayed.directPlay.originalFileClaim);

        for (int i = 1; i <= 8; ++i)
            movie.picture(first + i * frame);
        const auto& result = movie.session.snapshot();
        CAPTURE(position);
        CAPTURE(movie.io.seeks);
        CAPTURE(movie.io.seekTargetNs);
        CAPTURE(result.observedPositionNs);
        CAPTURE(result.error);
        CHECK(result.phase == media::SessionPhase::Playing);
        CHECK(result.positionVerified);
        CHECK(result.positionNs > position);
        CHECK(result.directPlay.originalFileClaim);
    }
}
