#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include "media/player_session.hpp"
#include "player/media_io_worker.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
// Starfish accepts the original load and the restoration. Only the French
// reload remains full, so the core's normal switch deadline triggers rollback.
struct StalledSwitch final : player::PipelineAdapter {
    explicit StalledSwitch(testsupport::VirtualClock& clock)
        : pipe(clock, {.inlineLoadCompleted = 1, .playingBeforePlayReturns = true,
                       .framePerAcceptedVideo = true}) {}
    testsupport::ScriptedPipeline pipe;
    int loads = 0;
    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        return pipe.load(spec, error);
    }
    player::FeedResult feed(const player::Packet& packet) override {
        return loads == 2 ? player::FeedResult::BufferFull : pipe.feed(packet);
    }
    bool play() override { return pipe.play(); }
    bool pause() override { return pipe.pause(); }
    bool unload(int ms, std::string& error) override { return pipe.unload(ms, error); }
    bool flush() override { return pipe.flush(); }
    bool pushEos() override { return pipe.pushEos(); }
    player::PipelineStats stats() const override { return pipe.stats(); }
};
} // namespace

/// Try French, wait for the player to restore English when the switch
/// times out, then turn on the embedded subtitles to follow the dialogue.
TEST_CASE("QA subtitles remain selectable after an audio rollback") {
    using namespace std::chrono;
    player::MediaIoWorker worker;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    auto adapter = std::make_unique<StalledSwitch>(clock);
    auto* pipeline = adapter.get();
    media::PlayerSession session(worker, std::move(adapter),
                                 {.subtitleFontPath = SILO_FIXTURE_DIR "/DejaVuSans.ttf"});
    media::PlaybackRequest request;
    request.source.uri = SILO_FIXTURE_DIR "/long-mixed.mkv";
    std::string error;
    REQUIRE_MESSAGE(session.open(request, error), error);
    const auto driveUntil = [&](auto ready) {
        const auto limit = steady_clock::now() + seconds(5);
        while (!ready() && steady_clock::now() < limit) {
            session.tick(clock.advance(20'000'000));
            if (session.snapshot().phase == media::SessionPhase::Terminal) return false;
            std::this_thread::sleep_for(milliseconds(1));
        }
        return ready();
    };
    REQUIRE_MESSAGE(driveUntil([&] { return session.snapshot().positionVerified; }),
                    session.snapshot().error);
    int french = -1, english = -1, subtitles = -1;
    for (const auto& stream : session.inventory()->streams) {
        if (stream.kind == player::StreamKind::Subtitle) subtitles = stream.index;
        if (stream.kind != player::StreamKind::Audio) continue;
        if (stream.language == "fra") french = stream.index;
        if (stream.language == "eng") english = stream.index;
    }
    REQUIRE(subtitles >= 0);
    REQUIRE(french >= 0);
    REQUIRE(english >= 0);
    REQUIRE(session.snapshot().audioStream == english);
    REQUIRE(session.selectAudio(french));
    REQUIRE_MESSAGE(driveUntil([&] {
        return session.audioSelection().state == player::AudioSelectionState::Refused;
    }), session.snapshot().error);
    REQUIRE(pipeline->loads == 3);
    REQUIRE(session.audioSelection().activeIndex == english);
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);
    const bool admitted = session.selectSubtitle(subtitles);
    CAPTURE(session.audioSelection().reason);
    CAPTURE(session.audioSelection().activeIndex);
    CAPTURE(subtitles);
    CAPTURE(session.subtitleSelection().error);
    CHECK(admitted);
    // Control: a seek refreshes the session's attempt key. The same worker
    // must accept the identical subtitle stream on the fresh segment.
    if (!admitted) {
        REQUIRE(session.seekToNs(30'000'000'000));
        REQUIRE_MESSAGE(session.selectSubtitle(subtitles), session.subtitleSelection().error);
    }
    REQUIRE_MESSAGE(session.stop(error), error);
}
