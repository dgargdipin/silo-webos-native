#include <doctest.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>

#include "media/player_session.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
std::shared_ptr<player::OpenedMedia> probeFixture(const std::string& path) {
    player::Demuxer demux;
    std::string error;
    REQUIRE_MESSAGE(demux.open(path, error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = demux.streams();
    inventory->durationNs = demux.durationNs();
    return inventory;
}
} // namespace

/// A concert remux has a default lossless 24-bit PCM mix and a Dolby Digital
/// compatibility track. The viewer presses Play without choosing the lossy mix.
TEST_CASE("QA default LPCM cannot silently become AC3") {
    player::StreamInfo video;
    video.index = 0;
    video.kind = player::StreamKind::Video;
    video.codecName = "hevc";
    video.width = 3840;
    video.height = 2160;

    player::StreamInfo pcm;
    pcm.index = 1;
    pcm.kind = player::StreamKind::Audio;
    pcm.codecName = "pcm_s24le";
    pcm.channels = 6;
    pcm.sampleRate = 48000;
    pcm.defaultTrack = true;
    auto ac3 = pcm;
    ac3.index = 2;
    ac3.codecName = "ac3";
    ac3.defaultTrack = false;

    const auto plan = player::planPlaybackRoute({video, pcm, ac3}, 0);
    CAPTURE(plan.audio.streamIndex);
    CAPTURE(plan.audio.wireCodec);
    if (plan.playable()) {
        CHECK(plan.audio.streamIndex == pcm.index);
    } else {
        CHECK_FALSE(plan.audio.attached());
    }
}

/// The viewer pauses a movie, seeks to one second, then presses Play again.
/// A pending seek must leave a way to resume without closing the movie.
TEST_CASE("QA Play can resume a seek made while paused") {
    using namespace std::chrono;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    behavior.playingBeforePlayReturns = true;
    behavior.framePerAcceptedVideo = true;
    auto adapter = std::make_unique<testsupport::ScriptedPipeline>(clock, behavior);
    auto* pipeline = adapter.get();
    testsupport::ScriptedMediaIo io;
    media::PlayerSession session(io, std::move(adapter));
    media::PlaybackRequest request;
    request.source.uri = SILO_FIXTURE_DIR "/spike-long-aac.mkv";
    io.inventory = probeFixture(request.source.uri);
    std::string error;
    REQUIRE_MESSAGE(session.open(request, error), error);
    session.tick(clock.advance(20'000'000));
    REQUIRE(io.selection.has_value());
    io.pushVideo(io.selection->video, 0);
    for (int i = 0; i < 50 && !session.snapshot().firstFrameSeen; ++i)
        session.tick(clock.advance(20'000'000));
    REQUIRE(session.snapshot().firstFrameSeen);
    REQUIRE(session.pause());
    pipeline->schedule({clock.nowNs(), 1, player::CallbackEvent::Paused, 0, {}});
    REQUIRE(pipeline->deliverDue() == 1);
    session.tick(clock.advance(20'000'000));
    REQUIRE(session.seekToNs(1'000'000'000));
    io.pushVideo(io.selection->video, 1'000'000'000);
    const auto packets = session.snapshot().fedVideo;
    const auto plays = pipeline->plays();
    const auto resumed = [&] {
        return session.snapshot().hasLanding && session.snapshot().phase == media::SessionPhase::Playing;
    };
    // Allow delayed landing or a return to Paused, and retry Play as a viewer would.
    for (int second = 0; second < 30 && !resumed(); ++second) {
        session.play();
        for (int frame = 0; frame < 50 && !resumed(); ++frame)
            session.tick(clock.advance(20'000'000));
    }
    CAPTURE(pipeline->plays() - plays);
    CAPTURE(session.snapshot().fedVideo - packets);
    CAPTURE(session.snapshot().hasLanding);
    CAPTURE(session.snapshot().phase == media::SessionPhase::Seeking);
    CAPTURE(session.snapshot().error);
    CHECK(resumed());
}

namespace {
// Starfish establishes the route's declaration from the Load transaction before
// the Load ABI call, and the firmware answers in the LOADCOMPLETED callback.
// Use the actual callback dispatcher to record the later ABI refusal and decide
// whether Play can run.
struct DeferredHdr : player::PipelineAdapter {
    player::PipelineStats evidence;
    player::EosTracker eos;
    player::SeekSetup seek;
    player::CallbackGap gap;
    std::mutex mutex;
    uint64_t seq = 0;
    bool playOk = false, playFailed = false;
    std::string pending;
    int feeds = 0;

    bool load(const player::LoadSpec& spec, std::string&) override {
        evidence.generation = 1;
        eos.reset(1);
        eos.setCallbackContext(1);
        player::declareHdrBeforeLoad(evidence, pending, spec.hdrInfoJson);
        return true;
    }
    bool setHdrInfo(const std::string& payload) override {
        pending = payload;
        evidence.hdrState = player::HdrSignalling::Pending;
        return true;
    }
    void completeLoad() {
        using player::CallbackEvent;
        player::CallbackDispatch dispatch({mutex, evidence, eos, seek, gap, seq,
                                           playOk, playFailed, pending});
        const auto actions = dispatch.onEvent(1, CallbackEvent::LoadCompleted, 0,
                                              "LOADCOMPLETED", 0, {}, 10);
        REQUIRE_FALSE(actions.wantHdr.empty());
        REQUIRE(dispatch.commitHdr(1, actions.wantHdr, true, false));
        if (actions.wantPlay && dispatch.admitPlay(1)) {
            REQUIRE(dispatch.commitPlay(1, true));
            dispatch.onEvent(1, CallbackEvent::Playing, 0, "PLAYING", 0, {}, 11);
        }
    }
    player::PipelineStats stats() const override { return evidence; }
    player::FeedResult feed(const player::Packet&) override {
        ++feeds;
        return player::FeedResult::Ok;
    }
    bool unload(int, std::string&) override { return true; }
    bool flush() override { return false; }
    bool play() override { return false; }
    bool pause() override { return false; }
    bool pushEos() override { return false; }
};
} // namespace

/// The viewer opens HDR10. Load completes asynchronously, and the TV refuses
/// the queued HDR metadata before the transport can start.
TEST_CASE("QA deferred HDR refusal stops playback before Feed") {
    testsupport::ScriptedMediaIo io;
    io.inventory = probeFixture(SILO_FIXTURE_DIR "/spike-hdr10.mp4");
    std::string error;
    DeferredHdr adapter;
    testsupport::VirtualClock clock;
    player::CoreConfig config;
    config.clockNs = [&] { return clock.nowNs(); };
    player::PlaybackCore core(io, {1, 1}, io.inventory, adapter, config);
    REQUIRE_MESSAGE(core.start({}, error), error);
    io.pushVideo(core.route().videoStreamIndex, 0);
    adapter.completeLoad();
    // The declaration travelled with the Load (never a post-Load call), and the
    // firmware answered it in the LOADCOMPLETED path.
    REQUIRE(adapter.evidence.hdrInfoSent == 1);
    REQUIRE(adapter.evidence.hdrInfoOk == 0);
    core.tick(clock.advance(16'000'000));
    CAPTURE(adapter.evidence.lastError);
    CAPTURE(core.snapshot().state == player::CoreState::Playing);
    CHECK_FALSE(adapter.playOk);
    CHECK_FALSE(core.snapshot().hdr.declarationAccepted.value_or(false));
    CHECK(adapter.feeds == 0);
    CHECK(core.snapshot().state == player::CoreState::Failed);
}
