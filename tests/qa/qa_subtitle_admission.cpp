#include <doctest.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
}

#include "media/player_session.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
// The session polls the subtitle lane from a separate worker thread.
struct CaptionLane : testsupport::ScriptedMediaIo {
    mutable std::mutex mutex;
    bool selectSubtitle(player::AttemptKey key, int index) override {
        std::lock_guard lock(mutex);
        return ScriptedMediaIo::selectSubtitle(key, index);
    }
    player::SubtitleIoState subtitleState() const override {
        std::lock_guard lock(mutex);
        return ScriptedMediaIo::subtitleState();
    }
};
} // namespace

/// Select French on a recording with a large authored ASS header. The
/// subtitle worker refuses it after admission. The session must pass that
/// refusal to the track chooser while the movie continues.
TEST_CASE("QA a late subtitle installation failure reaches the selection result") {
    using namespace std::chrono;
    player::Demuxer fixture;
    std::string error;
    REQUIRE_MESSAGE(fixture.open(SILO_FIXTURE_DIR "/ass-styled.mkv", error), error);
    const auto* original = fixture.findStream(player::StreamKind::Subtitle);
    REQUIRE(original);
    REQUIRE(original->codecName == "ass");
    auto track = *original;
    track.language = "fra";
    // Preserve the fixture's styles and add script comments beyond the
    // service's header limit. No malformed packet or absent font is needed.
    const std::string comment = "; Caption editor note about timing and placement\r\n";
    const auto limit = player::SubtitleService::Config{}.maxCodecPrivateBytes;
    while (track.extradata.size() <= limit)
        track.extradata.insert(track.extradata.end(), comment.begin(), comment.end());

    CaptionLane io;
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->streams = fixture.streams();
    io.inventory->streams.at(track.index) = track;
    io.inventory->durationNs = fixture.durationNs();
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    media::PlayerSession session(io, std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .playingBeforePlayReturns = true, .framePerAcceptedVideo = true}),
        {.subtitleFontPath = SILO_FIXTURE_DIR "/DejaVuSans.ttf"});
    media::PlaybackRequest req;
    req.source.uri = "https://cdn.test/episode.mkv?sig=QA_ONLY";
    REQUIRE_MESSAGE(session.open(req, error), error);
    const auto tick = [&] { session.tick(clock.advance(20'000'000)); };
    tick();
    REQUIRE(io.selection);
    io.pushVideo(io.selection->video, 0);
    tick();
    tick();
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);
    const bool admitted = session.selectSubtitle(track.index);
    if (admitted) {
        const auto until = steady_clock::now() + 3s;
        while (session.snapshot().subtitles.error == player::SubtitleError::None &&
               steady_clock::now() < until) {
            std::this_thread::sleep_for(2ms);
            tick();
        }
        REQUIRE(session.snapshot().subtitles.error == player::SubtitleError::Oversized);
        REQUIRE(session.snapshot().subtitles.installing == -1);
        tick();
    }
    const auto result = session.subtitleSelection();
    REQUIRE(result.requested == track.index);
    REQUIRE(result.applied != track.index);
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);
    CAPTURE(admitted);
    CAPTURE(session.snapshot().subtitles.errorDetail);
    CAPTURE(result.requested);
    CAPTURE(result.error);
    CHECK_FALSE(result.error.empty());
    REQUIRE_MESSAGE(session.stop(error), error);
}

/// Turn on the hearing-impaired DVB subtitles of a TV recording. The same
/// installed decoder should work under the stream name returned by FFmpeg,
/// with no text font required for these bitmap captions.
TEST_CASE("QA DVB recording captions open using the probed codec name") {
    const auto* installed = avcodec_find_decoder(AV_CODEC_ID_DVB_SUBTITLE);
    REQUIRE(installed);
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = 2;
    track.hearingImpaired = true;
    track.codecName = installed->name;
    // DVB composition and ancillary page IDs, both page 1.
    track.extradata = {0, 1, 0, 1};
    player::SubtitleDecoder decoder;
    std::string error;
    REQUIRE_MESSAGE(decoder.open(track, error), error);
    REQUIRE(decoder.isBitmapCodec());
    decoder.close();
    track.codecName = avcodec_get_name(installed->id);
    const bool opened = decoder.open(track, error);
    CAPTURE(installed->name);
    CAPTURE(track.codecName);
    CAPTURE(error);
    CHECK(opened);
    CHECK(player::SubtitleDecoder::isBitmapCodecName(track.codecName));
}
