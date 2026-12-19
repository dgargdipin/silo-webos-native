#include <doctest.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../support/scripted_media_io.hpp"
#include "../support/scripted_pipeline.hpp"
#include "media/player_session.hpp"
#include "player/media_io_worker.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

using testsupport::ScriptedMediaIo;
using namespace std::chrono_literals;

// Records exactly what the session submitted; owns no behavior the session
// is allowed to assume (no invented presentation, no auto-success).
struct FakeAdapter : player::PipelineAdapter {
    int loads = 0, feeds = 0, unloads = 0, plays = 0, pauses = 0, flushes = 0, arms = 0;
    int eosCalls = 0;
    uint64_t requests = 0;
    bool loadOk = true, playOk = true, pauseOk = true, unloadOk = true, flushOk = true;
    bool eosOk = true;
    bool reportPlayAccepted = true;
    // Play accepted, PLAYING withheld: the firmware that accepts the ABI call and
    // never reports the transport.
    bool reportPlayingObserved = true;
    bool settleEos = true;
    bool errorOnEos = false;
    int refuseNext = 0;
    bool feedFails = false;
    player::LoadSpec lastSpec;
    player::PipelineStats st;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        lastSpec = spec;
        if (!loadOk) { error = "fake load"; return false; }
        // The firmware completes the load and plays without an extra Play().
        st.loaded = true;
        st.playAccepted = reportPlayAccepted;
        // Accepted Play authorizes decoder input; PLAYING is the separate
        // transport observation the script reports.
        st.playing = reportPlayAccepted;
        st.playingObserved = reportPlayingObserved;
        st.loadCompleted++;
        st.generation = 1;
        return true;
    }
    player::FeedResult feed(const player::Packet& p) override {
        ++feeds;
        if (feedFails) return player::FeedResult::Error;
        if (refuseNext > 0) { --refuseNext; return player::FeedResult::BufferFull; }
        st.fedVideoPackets += p.kind == player::StreamKind::Video ? 1 : 0;
        st.fedAudioPackets += p.kind == player::StreamKind::Audio ? 1 : 0;
        // Only a real video packet advances presentation.
        if (p.kind == player::StreamKind::Video && p.hasPts) {
            st.hasPresentationPts = true;
            st.presentationPtsNs = p.ptsNs;
            ++st.frameReady;
        }
        return player::FeedResult::Ok;
    }
    bool unload(int, std::string& error) override {
        ++unloads;
        if (!unloadOk) { error = "fake unload"; return false; }
        // The teardown completion the adapter observed, like the real one.
        st.unloadCompleted++;
        st.loaded = false;
        return true;
    }
    bool flush() override {
        // Like the real adapter: a flush starts a new segment generation and
        // invalidates the old segment's presentation sample.
        ++flushes;
        if (!flushOk) return false;
        st.hasPresentationPts = false;
        st.presentationPtsNs = -1;
        ++st.generation;
        return true;
    }
    bool play() override {
        ++plays;
        if (!playOk) return false;
        // An accepted resume reopens feeding; transport observation is a
        // callback, never the ABI return value.
        st.playAccepted = true;
        st.playing = true;
        return true;
    }
    bool pause() override { ++pauses; return pauseOk; }
    // The genuine PLAYING callback for the current transport (the cumulative
    // count a resume baselines), as opposed to an accepted Play.
    void observePlaying() {
        st.playingObserved = true;
        ++st.playingCallbacks;
    }
    // EosTracker contract: reserve the request, then settle exactly that one.
    bool pushEos() override {
        ++eosCalls;
        if (!eosOk) return false;
        st.eosRequested = ++requests;
        st.eosPending = st.eosRequested;
        st.eosPendingGeneration = st.generation;
        st.endOfStream += 1;
        if (!settleEos) return true;
        st.eosCompleted = st.eosRequested;
        st.eosSettledRequest = st.eosRequested;
        st.eosSettledGeneration = st.generation;
        st.eosPending = 0;
        st.eosSettled = true;
        if (errorOnEos) {
            st.errors += 1;
            st.lastError = "decoder error";
            st.firstError = "decoder error";
        }
        return true;
    }
    void armSeek() override { ++arms; }
    player::PipelineStats stats() const override { return st; }
};

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

media::PlaybackRequest mediaRequest(const std::string& uri) {
    media::PlaybackRequest req;
    req.source.uri = uri;
    req.windowId = "wayland-window";
    return req;
}

player::StreamInfo videoStream(int index, const char* codec) {
    player::StreamInfo s;
    s.index = index;
    s.kind = player::StreamKind::Video;
    s.codecName = codec;
    s.width = 320;
    s.height = 180;
    s.fpsRate = 15;
    s.fpsScale = 1;
    return s;
}

player::StreamInfo audioStream(int index, const char* codec) {
    player::StreamInfo s;
    s.index = index;
    s.kind = player::StreamKind::Audio;
    s.codecName = codec;
    s.channels = 2;
    s.sampleRate = 48000;
    return s;
}

std::shared_ptr<player::OpenedMedia> mediaInventory() {
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = {videoStream(0, "h264"), audioStream(1, "aac"), audioStream(2, "aac")};
    inventory->durationNs = 40000000000LL;
    return inventory;
}

// The same inventory plus one subtitle track: a bitmap codec, so the lane needs
// no face to be installed and the test is about the overlay, not about fonts.
std::shared_ptr<player::OpenedMedia> mediaInventoryWithSubtitle() {
    auto inventory = mediaInventory();
    player::StreamInfo subtitle;
    subtitle.index = 3;
    subtitle.kind = player::StreamKind::Subtitle;
    subtitle.codecName = "pgssub";
    inventory->streams.push_back(subtitle);
    return inventory;
}

// Scripts the producer's handoff for one clip: interleaved video/audio packets
// 100 ms apart, then the honest EOF watermark after the last one.
void scriptClip(ScriptedMediaIo& io, int count) {
    for (int i = 0; i < count; ++i) {
        io.pushVideo(0, i * 100000000LL);
        io.pushAudio(1, i * 100000000LL);
    }
    io.publishEndOfInput(io.lastSequence());
}

// One admitted request: a real fixture path (so the source probe accepts it)
// whose media the scripted producer publishes.
struct SessionFixture {
    ScriptedMediaIo io;
    std::unique_ptr<FakeAdapter> adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    std::unique_ptr<media::PlayerSession> session;
    int64_t nowNs = 0;

    explicit SessionFixture(media::SessionConfig cfg = {}) {
        io.inventory = mediaInventory();
        session = std::make_unique<media::PlayerSession>(io, std::move(adapter), cfg);
    }
    static media::PlaybackRequest request() {
        media::PlaybackRequest req;
        req.source.uri = fixture("spike-clear.mkv");
        req.windowId = "wayland-window";
        return req;
    }
    bool tickTo(media::SessionPhase phase, int maxTicks = 20000) {
        for (int i = 0; i < maxTicks && session->snapshot().phase != phase; ++i) {
            session->tick(nowNs);
            nowNs += 1000000;
        }
        return session->snapshot().phase == phase;
    }
    bool tickUntilTerminal(int maxTicks = 20000) {
        return tickTo(media::SessionPhase::Terminal, maxTicks);
    }
    bool tickToVerifiedPosition(int64_t expected, int maxTicks = 200) {
        for (int i = 0; i < maxTicks && !session->snapshot().positionVerified; ++i) {
            session->tick(nowNs);
            nowNs += 1000000;
        }
        return session->snapshot().positionVerified && session->snapshot().positionNs == expected;
    }
    std::string error;
};

// One sample of the real monotonic clock, in the unit every tick uses.
int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

TEST_CASE("m3 session opens a scripted attempt through the planned route") {
    SessionFixture f;
    f.session->open(SessionFixture::request(), f.error);
    // The open is admitted, not completed: no pipeline work happens before the
    // producer publishes the probe inventory.
    CHECK(f.fake->loads == 0);
    CHECK(f.session->snapshot().phase == media::SessionPhase::Opening);
    CHECK(f.session->tick(f.nowNs));
    CHECK(f.fake->loads == 1);
    CHECK(f.fake->plays == 0); // initial Play belongs to the ADAPTER load path
    CHECK(f.fake->lastSpec.videoCodec == "H264");
    CHECK(f.fake->lastSpec.audioCodec == "AAC");
    CHECK(f.fake->lastSpec.needAudio);
    CHECK(f.fake->lastSpec.windowId == "wayland-window");
    CHECK(f.session->snapshot().videoStream == f.session->route().videoStreamIndex);
    CHECK(f.session->snapshot().audioStream == f.session->route().audio.streamIndex);
    CHECK(f.session->snapshot().durationNs > 0);
    CHECK_FALSE(f.session->snapshot().hasPosition); // requested != observed
    CHECK(f.io.opens == 1);
    CHECK(f.io.lastResource == fixture("spike-clear.mkv"));
}

TEST_CASE("m3 session fails fast without loading the pipeline") {
    SessionFixture f;
    CHECK_FALSE(f.session->open(mediaRequest(fixture("definitely-not-here.mkv")),
                                f.error));
    CHECK(f.session->snapshot().state == media::SessionState::Failed);
    CHECK_FALSE(f.session->snapshot().error.empty());
    CHECK(f.fake->loads == 0); // no pipeline work for an unreadable source
    CHECK(f.io.opens == 0);    // ... and no producer attempt either
}

TEST_CASE("m3 session reports a failed open as Failed, never as playback") {
    ScriptedMediaIo io;
    io.openOk = false;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    CHECK_FALSE(session.open(mediaRequest(fixture("spike-clear.mkv")), error));
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(fake->loads == 0);
}

TEST_CASE("m3 session open deadline ends in Failed, not Playing") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishOpened = false; // the producer never publishes the probe result
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::SessionConfig cfg;
    cfg.openTimeoutNs = 50000000; // 50 ms
    media::PlayerSession session(io, std::move(adapter), cfg);
    std::string error;
    REQUIRE(session.open(mediaRequest(fixture("spike-clear.mkv")), error));
    int64_t now = 0;
    for (int i = 0; i < 200 && session.snapshot().phase == media::SessionPhase::Opening; ++i) {
        session.tick(now);
        now += 1000000;
    }
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("timed out") != std::string::npos);
    CHECK(fake->loads == 0); // no pipeline work without a probe result
}

TEST_CASE("m3 session reports cancellation during open as Cancelled") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishOpened = false;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(mediaRequest(fixture("spike-clear.mkv")), error));
    session.tick(0);
    REQUIRE(session.snapshot().phase == media::SessionPhase::Opening);
    io.publish(player::IoEvent::Kind::Cancelled, io.lastKey);
    session.tick(1000000);
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Cancelled);
    CHECK(session.snapshot().state != media::SessionState::Failed);
    CHECK(fake->loads == 0);
}

TEST_CASE("m3 session close is requested and acknowledged exactly once") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.session->tick(f.nowNs));
    REQUIRE(f.session->stop(f.error));
    CHECK(f.io.cancels == 1);
    CHECK(f.io.closes == 1);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Succeeded);
    // A second teardown does not touch the producer again.
    REQUIRE(f.session->stop(f.error));
    CHECK(f.io.closes == 1);
}

TEST_CASE("m3 session transport transitions and refusals are explicit") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::Playing));

    REQUIRE(f.session->pause());
    CHECK(f.session->snapshot().state == media::SessionState::Paused);
    CHECK(f.session->tick(f.nowNs) == false); // paused: not playing
    REQUIRE(f.session->seekToNs(1000000000));
    CHECK(f.fake->flushes == 1);
    CHECK(f.fake->arms == 1);
    CHECK(f.io.seeks == 1);
    CHECK(f.session->snapshot().requestedPositionNs == 1000000000);

    // A paused seek stays Paused: Seeking used to publish a phase that play()
    // then refused, trapping the session. Resume is admitted and the landing
    // it owes is still pending.
    CHECK(f.session->snapshot().phase == media::SessionPhase::Paused);
    CHECK_FALSE(f.session->snapshot().hasLanding);
    CHECK_FALSE(f.session->snapshot().positionVerified); // not checkpoint eligible
    REQUIRE(f.session->play());
    // An accepted resume is readiness, not transport observation: the attempt
    // reports Starting until a fresh PLAYING callback belongs to the resume.
    CHECK(f.session->snapshot().phase == media::SessionPhase::Starting);
    CHECK(f.session->snapshot().phase != media::SessionPhase::Playing);
    REQUIRE(f.session->stop(f.error));
    CHECK(f.fake->unloads == 1);
    CHECK(f.session->snapshot().phase == media::SessionPhase::Terminal);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::UserStop);

    // A pipeline that refuses the seek's flush is terminal with its cause.
    SessionFixture g;
    REQUIRE(g.session->open(SessionFixture::request(), g.error));
    REQUIRE(g.tickTo(media::SessionPhase::Playing));
    g.fake->flushOk = false;
    CHECK_FALSE(g.session->seekToNs(0));
    CHECK(g.session->snapshot().phase == media::SessionPhase::Terminal);
    CHECK(g.session->snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(g.session->snapshot().error.find("flush") != std::string::npos);
}

TEST_CASE("m3 session unload failure is reported") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.session->tick(f.nowNs));
    f.fake->unloadOk = false;
    CHECK_FALSE(f.session->stop(f.error));
    CHECK(f.session->snapshot().phase == media::SessionPhase::Terminal);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Failed);
    CHECK(f.session->snapshot().cleanupError.find("unload") != std::string::npos);
    // The playback had no error of its own: teardown must not invent one.
    CHECK(f.session->snapshot().error.empty());
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::UserStop);
}

TEST_CASE("m3 session plays the whole scripted attempt and settles EOS") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    scriptClip(f.io, 30);
    REQUIRE(f.tickUntilTerminal());
    CHECK(f.session->snapshot().phase == media::SessionPhase::Terminal);
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::NaturalEnd);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Pending);
    CHECK(f.session->snapshot().state == media::SessionState::Stopped);
    CHECK(f.fake->eosCalls == 1);              // completion came from settled EOS
    CHECK(f.session->snapshot().firstFrameSeen);
    CHECK(f.session->snapshot().hasPosition);  // published from a video packet
    CHECK(f.session->snapshot().positionVerified);
    CHECK(f.fake->feeds > 0);

    // The only teardown path resolves the owed unload and keeps the outcome.
    REQUIRE(f.session->stop(f.error));
    CHECK(f.fake->unloads == 1);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::NaturalEnd);
}

TEST_CASE("m3 session backs off on BufferFull and fails on real refusal") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    scriptClip(f.io, 30);
    f.fake->refuseNext = 3;
    for (int i = 0; i < 10; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    CHECK(f.session->snapshot().state == media::SessionState::Playing);
    CHECK(f.session->snapshot().error.empty());
    CHECK(f.session->snapshot().refused > 0);

    f.fake->feedFails = true;
    for (int i = 0; i < 10; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    CHECK(f.session->snapshot().state == media::SessionState::Failed);
    CHECK(f.session->snapshot().error.find("refused") != std::string::npos);
}

TEST_CASE("m3 session refuses an unplayable route without starting the pipeline") {
    // A single TrueHD track has no pipeline route and no alternative: the
    // session must refuse, not substitute or play.
    ScriptedMediaIo io;
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = {videoStream(0, "h264"), audioStream(1, "truehd")};
    inventory->durationNs = 40000000000LL;
    io.inventory = inventory;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(mediaRequest(fixture("spike-truehd.mkv")), error));
    session.tick(0);
    CHECK(fake->loads == 0);
    CHECK(session.snapshot().audioStream == -1);
    CHECK(session.snapshot().disposition == player::RouteDisposition::Unsupported);
    CHECK(session.snapshot().error.find("truehd") != std::string::npos);
    CHECK(session.snapshot().state == media::SessionState::Failed);
}

TEST_CASE("m3 session asks for an audio choice on the already opened resource") {
    ScriptedMediaIo io;
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = {videoStream(0, "h264"), audioStream(1, "truehd"),
                          audioStream(2, "aac")};
    inventory->durationNs = 40000000000LL;
    io.inventory = inventory;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(mediaRequest(fixture("spike-clear.mkv")), error));
    session.tick(0);
    CHECK(session.snapshot().phase == media::SessionPhase::ChoosingAudio);
    REQUIRE(session.snapshot().audioCandidates.size() == 2);
    CHECK(session.snapshot().audioStream == -1);
    CHECK(fake->loads == 0);

    // The viewer's choice routes exactly that track: no second media open, no
    // automatic substitution.
    REQUIRE(session.chooseAudio(2));
    CHECK(io.opens == 1);
    CHECK(fake->loads == 1);
    CHECK(session.snapshot().audioStream == 2);
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);
    CHECK(session.snapshot().disposition == player::RouteDisposition::Playable);
}

TEST_CASE("m3 session refuses a second open instead of resetting the attempt") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    const uint64_t attempt = f.session->snapshot().attempt;
    CHECK(f.session->snapshot().phase == media::SessionPhase::Opening);

    std::string secondError;
    CHECK_FALSE(f.session->open(SessionFixture::request(), secondError));
    CHECK(secondError == "session already open");
    CHECK(f.fake->loads == 0); // no pipeline work for a refused open
    CHECK(f.session->snapshot().attempt == attempt);
    CHECK(f.session->snapshot().phase == media::SessionPhase::Opening);
}

TEST_CASE("m3 session admits transport only in its phase") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    // Still Opening: no transport is admissible and nothing was loaded.
    CHECK_FALSE(f.session->pause());
    CHECK_FALSE(f.session->play());
    REQUIRE(f.session->tick(f.nowNs));
    f.nowNs += 1000000;

    // The firmware completed Load and observed PLAYING: the attempt is Playing
    // and a pause is admissible, while a second play is not (only Paused).
    CHECK(f.session->snapshot().phase == media::SessionPhase::Playing);
    CHECK_FALSE(f.session->play());

    // A seek is admitted and publishes Seeking until the new segment lands.
    REQUIRE(f.session->seekToNs(1000000000));
    CHECK(f.session->snapshot().phase == media::SessionPhase::Seeking);
    CHECK_FALSE(f.session->snapshot().positionVerified); // not checkpoint eligible
    f.io.pushVideo(0, 1000000000);
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    REQUIRE(f.session->snapshot().hasLanding);
    CHECK(f.session->snapshot().landingNs == 1000000000);
    CHECK(f.session->snapshot().hasObservedPosition);
    CHECK(f.session->snapshot().observedPositionNs == 1000000000);
    CHECK_FALSE(f.session->snapshot().positionVerified);
    f.io.pushVideo(0, 1100000000);
    REQUIRE(f.tickToVerifiedPosition(1100000000));

    // Resume is admitted from Paused only, and it is pending transport
    // observation rather than a claimed Playing phase.
    REQUIRE(f.session->pause());
    CHECK(f.session->snapshot().phase == media::SessionPhase::Paused);
    REQUIRE(f.session->play());
    CHECK(f.session->snapshot().phase == media::SessionPhase::Starting);
    CHECK_FALSE(f.session->play()); // a pending resume is not Paused

    // Choosing an audio track is not an available operation here.
    CHECK_FALSE(f.session->chooseAudio(1));
    CHECK(f.fake->loads == 1);
}

TEST_CASE("m3 session reports a decoder error during drain as failure, not natural end") {
    SessionFixture f;
    f.fake->errorOnEos = true;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    scriptClip(f.io, 20);
    REQUIRE(f.tickUntilTerminal());
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(f.session->snapshot().state == media::SessionState::Failed);
    CHECK(f.session->snapshot().error.find("decoder error") != std::string::npos);

    // Teardown resolves the unload but keeps the observed failure.
    REQUIRE(f.session->stop(f.error));
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(f.session->snapshot().state == media::SessionState::Failed);
    CHECK(f.session->snapshot().error.find("decoder error") != std::string::npos);
}

TEST_CASE("m3 session refuses to turn a missing Play acceptance into playback") {
    SessionFixture f;
    f.fake->reportPlayAccepted = false;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    scriptClip(f.io, 20);
    for (int i = 0; i < 100; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    CHECK(f.session->snapshot().phase != media::SessionPhase::Playing);
    CHECK_FALSE(f.session->snapshot().playAccepted);
    CHECK(f.fake->feeds == 0);
}

TEST_CASE("m3 session admits a resume after a paused seek and lands") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    REQUIRE(f.session->pause());
    REQUIRE(f.session->seekToNs(2000000000));
    CHECK(f.session->snapshot().phase == media::SessionPhase::Paused);

    // Resume is the only operation that moves a paused pipeline: it must be
    // admitted, and the pending seek must still land afterwards.
    REQUIRE(f.session->play());
    CHECK(f.session->snapshot().hasLanding == false);
    f.io.pushVideo(0, 2000000000);
    f.io.pushVideo(0, 2100000000);
    for (int i = 0; i < 200 && !f.session->snapshot().hasLanding; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    REQUIRE(f.session->snapshot().hasLanding);
    CHECK(f.session->snapshot().landingTargetNs == 2000000000);
    CHECK(f.session->snapshot().landingNs == 2100000000);
    CHECK(f.session->snapshot().hasObservedPosition);
    CHECK(f.session->snapshot().observedPositionNs == 2100000000);
    // Astra H10: the landing is observed, but the resumed transport is
    // unobserved, so the sample is not checkpoint eligible yet -- the rule that
    // keeps a failed resume from becoming a checkpoint or a watched state. The
    // session reports Starting, never Playing.
    CHECK_FALSE(f.session->snapshot().positionVerified);
    CHECK(f.session->snapshot().phase == media::SessionPhase::Starting);
    CHECK(f.session->snapshot().state != media::SessionState::Playing);

    // PLAYING proves resumed transport, but the same frozen landing still
    // cannot replace the checkpoint absent later current-segment motion.
    f.fake->observePlaying();
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    CHECK(f.session->snapshot().observedPositionNs == 2100000000);
    CHECK_FALSE(f.session->snapshot().positionVerified);
    f.io.pushVideo(0, 2200000000);
    REQUIRE(f.tickToVerifiedPosition(2200000000));
}

TEST_CASE("m3 session resumes a paused seek on the PLAYING callback that follows it [qa-f002]") {
    // QA F002 end to end: open, wait for a frame, pause, deliver PAUSED, seek to
    // 1 s, press Play. The seek lands and playback resumes; the pre-pause
    // PLAYING callback is not evidence about the resumed transport.
    testsupport::VirtualClock clock;
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;          // the firmware owns the initial Play
    behavior.playingBeforePlayReturns = true;  // PLAYING raised from inside Play()
    behavior.framePerAcceptedVideo = true;     // an accepted packet presents
    auto adapter = std::make_unique<testsupport::ScriptedPipeline>(clock, behavior);
    auto* pipeline = adapter.get();
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE_MESSAGE(session.open(SessionFixture::request(), error), error);
    session.tick(clock.advance(20000000));
    REQUIRE(io.selection.has_value());
    io.pushVideo(io.selection->video, 0);
    for (int i = 0; i < 50 && !session.snapshot().firstFrameSeen; ++i)
        session.tick(clock.advance(20000000));
    REQUIRE(session.snapshot().firstFrameSeen);
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);

    REQUIRE(session.pause());
    pipeline->schedule({clock.nowNs(), 1, player::CallbackEvent::Paused, 0, {}});
    REQUIRE(pipeline->deliverDue() == 1);
    session.tick(clock.advance(20000000));
    REQUIRE(session.snapshot().phase == media::SessionPhase::Paused);

    REQUIRE(session.seekToNs(1000000000));
    CHECK(session.snapshot().phase == media::SessionPhase::Paused);
    io.pushVideo(io.selection->video, 1000000000);
    const auto callbackBase = session.pipelineStats().playingCallbacks;
    REQUIRE(session.play());
    // An accepted resume is readiness, not observation: Starting until the
    // genuine callback for this transport arrives.
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);
    CHECK(session.pipelineStats().playingCallbacks > callbackBase);
    for (int i = 0; i < 50 && session.snapshot().phase != media::SessionPhase::Playing; ++i)
        session.tick(clock.advance(20000000));
    CAPTURE(session.snapshot().error);
    CHECK(session.snapshot().phase == media::SessionPhase::Playing);
    CHECK(session.snapshot().state == media::SessionState::Playing);
    CHECK(session.snapshot().error.empty());
    REQUIRE(session.snapshot().hasLanding);
    CHECK(session.snapshot().landingTargetNs == 1000000000);
    CHECK(session.snapshot().landingNs == 1000000000);
    CHECK(session.snapshot().hasObservedPosition);
    CHECK(session.snapshot().observedPositionNs == 1000000000);
    CHECK_FALSE(session.snapshot().positionVerified);

    io.pushVideo(io.selection->video, 1100000000);
    for (int i = 0; i < 50 && !session.snapshot().positionVerified; ++i)
        session.tick(clock.advance(20000000));
    REQUIRE(session.snapshot().positionVerified);
    CHECK(session.snapshot().positionNs == 1100000000);
}

TEST_CASE("m3 session never reports a failed cleanup as success on a repeated stop") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.session->tick(f.nowNs));
    f.fake->unloadOk = false;
    CHECK_FALSE(f.session->stop(f.error));
    CHECK(f.fake->unloads == 1);
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Failed);

    // Nothing since the failure observed a teardown and a second Unload is
    // forbidden, so a repeat must not turn it into a successful cleanup.
    std::string secondError;
    CHECK_FALSE(f.session->stop(secondError));
    CHECK(f.fake->unloads == 1); // one call, still one
    CHECK(f.session->snapshot().cleanup == media::CleanupResult::Failed);
    CHECK_FALSE(secondError.empty());
    CHECK(secondError == f.session->snapshot().cleanupError);
}

TEST_CASE("m3 session pause_resume_requires_current_transport_evidence [resume-a9]") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    REQUIRE(f.session->pause());
    CHECK(f.session->snapshot().phase == media::SessionPhase::Paused);

    f.io.pushVideo(0, 100000000); // media is available for the resumed transport
    REQUIRE(f.session->play());
    // An accepted Play is readiness, not observation: the session is Starting
    // the instant resume returns, never Playing.
    CHECK(f.session->snapshot().phase == media::SessionPhase::Starting);
    CHECK(f.session->snapshot().state != media::SessionState::Playing);
    for (int i = 0; i < 100; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    // Still pending: the pre-pause PLAYING is not evidence about the resumed
    // transport. The positive path is the fresh PLAYING callback that follows
    // the resume, covered by the [qa-f002] test above.
    CHECK(f.session->snapshot().phase == media::SessionPhase::Starting);
    CHECK(f.session->snapshot().state != media::SessionState::Playing);
}

TEST_CASE("m3 session terminal_adapter_sample_survives_stop") {
    SessionFixture f;
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    f.io.pushVideo(0, 0);
    f.session->tick(f.nowNs);
    f.nowNs += 1000000;
    REQUIRE(f.session->stop(f.error));

    // The core is gone: the retained sample is the final adapter evidence, not
    // a default-constructed record published as measured zeros.
    CHECK(f.session->hasTerminalSample());
    const player::PipelineStats& terminal = f.session->terminalStats();
    CHECK(terminal.loadCompleted == 1);   // historical: the Load completed
    CHECK_FALSE(terminal.loaded);         // current: the pipeline was unloaded
    CHECK(terminal.unloadCompleted == 1); // observed teardown completion
    CHECK(terminal.fedVideoPackets > 0);
    CHECK(f.session->pipelineStats().unloadCompleted == 1);
    // Playback outcome and cleanup result stay independent fields.
    CHECK(f.session->terminalSnapshot().outcome == media::SessionOutcome::UserStop);
    CHECK(f.session->terminalSnapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(f.session->terminalSnapshot().attempt == f.session->snapshot().attempt);
}

TEST_CASE("m3 session reopen_uses_fresh_worker_attempt") {
    player::MediaIoWorker worker;
    uint64_t previous = 0;
    for (int open = 0; open < 2; ++open) {
        auto adapter = std::make_unique<FakeAdapter>();
        FakeAdapter* fake = adapter.get();
        media::PlayerSession session(worker, std::move(adapter));
        std::string error;
        REQUIRE(session.open(mediaRequest(fixture("spike-clear.mkv")), error));
        // One worker, two consecutive opens: the attempt identity advances, so
        // the worker never refuses a reused session id and evidence can tell
        // the attempts apart.
        CHECK(session.snapshot().attempt > previous);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!session.snapshot().firstFrameSeen &&
               session.snapshot().phase != media::SessionPhase::Terminal &&
               std::chrono::steady_clock::now() < deadline) {
            session.tick(steadyNs());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE_MESSAGE(session.snapshot().firstFrameSeen, session.snapshot().error);
        CHECK(fake->loads == 1);
        if (open > 0) CHECK(session.snapshot().attempt != previous);
        previous = session.snapshot().attempt;

        REQUIRE(session.stop(error));
        // Each attempt retains its own terminal sample after teardown.
        CHECK(session.hasTerminalSample());
        CHECK(session.terminalSnapshot().attempt == previous);
        CHECK(session.terminalStats().loadCompleted == 1);
        CHECK(session.terminalStats().unloadCompleted == 1);
        CHECK(session.terminalStats().fedVideoPackets > 0);
    }
    CHECK(worker.stats().packetsPushed > 0);
}

namespace {

// The probe inventory with chapters 10 s apart: a chapter jump then has a
// target that is not the position playback is already at. `durationNs` 0 is the
// container declaring no duration at all.
std::shared_ptr<player::OpenedMedia> chapteredInventory(int64_t durationNs = 40000000000LL) {
    auto inventory = mediaInventory();
    inventory->durationNs = durationNs;
    inventory->chapters = {{0, 10000000000LL, "Intro"},
                           {10000000000LL, 20000000000LL, "Main"},
                           {20000000000LL, 0, "End"}};
    return inventory;
}

media::SessionConfig startDecisionConfig() {
    media::SessionConfig cfg;
    cfg.awaitStartDecision = true;
    return cfg;
}

} // namespace

TEST_CASE("m3 session probe can wait for a start decision without feeding") {
    SessionFixture f(startDecisionConfig());
    f.io.inventory = chapteredInventory();
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    CHECK(f.session->snapshot().phase == media::SessionPhase::Opening);
    CHECK(f.session->inventory() == nullptr); // nothing probed yet

    f.session->tick(f.nowNs);
    f.nowNs += 1000000;
    REQUIRE(f.session->snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    // The decision point is between the probe and the pipeline: the resource is
    // open once, and nothing is prepared, loaded or fed before the caller says
    // where playback starts.
    CHECK(f.io.opens == 1);
    CHECK(f.io.prepares == 0);
    CHECK(f.fake->loads == 0);
    CHECK(f.fake->feeds == 0);
    CHECK_FALSE(f.session->snapshot().hasPosition);

    // The inventory and the chapter list are published before the decision.
    REQUIRE(f.session->inventory() != nullptr);
    CHECK(f.session->inventory()->chapters.size() == 3);
    const player::ChapterNavigation* chapters = f.session->chapters();
    REQUIRE(chapters != nullptr);
    CHECK(chapters->count() == 3);
    CHECK(chapters->entries()[1].label == "0:00:10 - Main");

    // Waiting is stable: more ticks neither start nor feed anything, and the
    // chapter list is the one object built from the probe inventory.
    for (int i = 0; i < 50; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    CHECK(f.session->snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    CHECK(f.io.prepares == 0);
    CHECK(f.fake->feeds == 0);
    CHECK(f.session->chapters() == chapters);
    REQUIRE(f.session->stop(f.error));
    CHECK(f.io.opens == 1);
    CHECK(f.fake->loads == 0);
}

TEST_CASE("m3 session continueOpen uses the original demux attempt") {
    SessionFixture f(startDecisionConfig());
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::AwaitingStartDecision));
    REQUIRE(f.session->continueOpen(5000000000LL));

    // One open, one prepare: the resume position rides the attempt the probe
    // already opened instead of a second open of the same resource.
    CHECK(f.io.opens == 1);
    CHECK(f.io.prepares == 1);
    REQUIRE(f.io.selection.has_value());
    CHECK(f.io.selection->startNs == 5000000000LL);
    CHECK(f.fake->loads == 1);
    CHECK(f.fake->lastSpec.ptsToDecodeNs == 5000000000LL);
    CHECK(f.session->snapshot().requestedPositionNs == 5000000000LL);
    CHECK(f.session->inventory() != nullptr);

    // The decision point is spent: a second continueOpen neither reopens nor
    // restarts the attempt.
    CHECK_FALSE(f.session->continueOpen(0));
    CHECK(f.io.opens == 1);
    CHECK(f.io.prepares == 1);
    CHECK(f.fake->loads == 1);
}

TEST_CASE("m3 session chapter jump preserves the requested and observed positions separately") {
    SessionFixture f(startDecisionConfig());
    f.io.inventory = chapteredInventory();
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::AwaitingStartDecision));
    REQUIRE(f.session->continueOpen(0));
    f.io.pushVideo(0, 0);
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    // A second sample in the same segment is what verifies the position: a
    // sample read while Loading is not yet a verified position.
    f.io.pushVideo(0, 100000000LL);
    f.session->tick(f.nowNs);
    f.nowNs += 1000000;
    REQUIRE(f.session->snapshot().positionVerified);
    const int64_t observedBefore = f.session->snapshot().observedPositionNs;
    REQUIRE(f.session->chapters() != nullptr);
    REQUIRE(f.session->chapters()->currentIndex(observedBefore) == 0);

    REQUIRE(f.session->seekChapter(1));
    // The requested target is the chapter start; the observed sample is still
    // the pre-seek one and is no longer checkpoint eligible.
    CHECK(f.session->snapshot().requestedPositionNs == 10000000000LL);
    CHECK(f.session->snapshot().observedPositionNs == observedBefore);
    CHECK_FALSE(f.session->snapshot().hasLanding);
    CHECK_FALSE(f.session->snapshot().positionVerified);

    // The container lands on a keyframe before the chapter start: the landing
    // is reported where it actually is, never as the requested chapter start.
    f.io.pushVideo(0, 9000000000LL);
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    CHECK(f.session->snapshot().hasLanding);
    CHECK(f.session->snapshot().landingTargetNs == 10000000000LL);
    CHECK(f.session->snapshot().landingNs == 9000000000LL);
    CHECK(f.session->snapshot().observedPositionNs == 9000000000LL);
    CHECK(f.session->snapshot().requestedPositionNs == 10000000000LL);
    CHECK(f.session->chapters()->currentIndex(f.session->snapshot().observedPositionNs) == 0);

    // An index that is not a chapter is refused instead of seeking to 0.
    CHECK_FALSE(f.session->seekChapter(99));
    CHECK_FALSE(f.session->seekChapter(-1));
}

TEST_CASE("m3 session unknown duration does not invent a timeline") {
    SessionFixture f(startDecisionConfig());
    f.io.inventory = chapteredInventory(0); // the container declares no duration
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    f.session->tick(f.nowNs);
    f.nowNs += 1000000;
    REQUIRE(f.session->snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    CHECK(f.session->snapshot().durationNs == 0);
    REQUIRE(f.session->chapters() != nullptr);
    // Chapter starts stay as the container declared them instead of being
    // clamped to a duration nobody observed.
    CHECK(f.session->chapters()->count() == 3);
    CHECK(f.session->chapters()->jumpTarget(2) == 20000000000LL);

    REQUIRE(f.session->continueOpen(0));
    f.io.pushVideo(0, 0);
    REQUIRE(f.tickTo(media::SessionPhase::Playing));
    REQUIRE(f.session->seekChapter(2));
    CHECK(f.session->snapshot().requestedPositionNs == 20000000000LL);
    CHECK(f.session->snapshot().durationNs == 0);
}

TEST_CASE("an unknown display size degrades visibly") {
    // The canvas is the display surface (libass positions cues, scales fonts and
    // applies margins against it), so a caller that observed no display size
    // falls back to the routed video. That substitution is published as a
    // degradation reason instead of leaving a silently thumbnail-scale layout.
    const auto degradationFor = [](int displayWidth, int displayHeight, const char* codec) {
        media::SessionConfig config;
        config.displayWidth = displayWidth;
        config.displayHeight = displayHeight;
        // The face the renderer registers: a text track needs one to install.
        config.subtitleFontPath = fixture("DejaVuSans.ttf");
        SessionFixture f(config);
        f.io.inventory = mediaInventoryWithSubtitle();
        f.io.inventory->streams.front().width = 1920;
        f.io.inventory->streams.front().height = 1080;
        f.io.inventory->streams.back().codecName = codec;
        REQUIRE(f.session->open(SessionFixture::request(), f.error));
        REQUIRE(f.tickTo(media::SessionPhase::Playing));
        REQUIRE(f.session->selectSubtitle(3));
        for (int i = 0; i < 400 && f.session->subtitleSelection().applied != 3; ++i) {
            f.session->tick(f.nowNs);
            f.nowNs += 1000000;
            std::this_thread::sleep_for(2ms);
        }
        REQUIRE(f.session->subtitleSelection().applied == 3);
        const std::string degradation = f.session->subtitleState().degradation;
        REQUIRE(f.session->stop(f.error));
        return degradation;
    };

    // A known display is the canvas: nothing was substituted, so nothing is
    // published as degraded.
    CHECK(degradationFor(1920, 1080, "pgssub").empty());
    // An unknown display says why the layout is not the display's.
    CHECK(degradationFor(0, 0, "pgssub") == "display_canvas_unknown");
    // Both substitutions at once are both published, so neither reason hides the
    // other for a plain-text track on a caller with no display size.
    CHECK(degradationFor(0, 0, "subrip") == "built_in_style,display_canvas_unknown");
}

TEST_CASE("a seek and an off withdraw the subtitle overlay on the same call") {
    SessionFixture f;
    f.io.inventory = mediaInventoryWithSubtitle();
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    REQUIRE(f.tickTo(media::SessionPhase::Playing));

    std::vector<player::SubtitleFrame> handed;
    f.session->setSubtitleOverlaySink(
        [&](const player::SubtitleFrame& frame) { handed.push_back(frame); });
    REQUIRE(f.session->selectSubtitle(3));
    // The selection's install publishes its cleared overlay; the session hands
    // every composed frame to the display owner on a tick.
    for (int i = 0; i < 200 && handed.empty(); ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
        std::this_thread::sleep_for(2ms);
    }
    REQUIRE_FALSE(handed.empty());

    // A seek withdraws the pixels in the seeking call itself: no tick, no
    // composed frame, the display was handed the clear before seekToNs returned.
    const size_t beforeSeek = handed.size();
    REQUIRE(f.session->seekToNs(5000000000LL));
    REQUIRE(handed.size() > beforeSeek);
    CHECK_FALSE(handed.back().visible);
    CHECK_FALSE(f.session->subtitleState().visible);

    // Off does the same on its own call.
    const size_t beforeOff = handed.size();
    REQUIRE(f.session->disableSubtitles());
    REQUIRE(handed.size() > beforeOff);
    CHECK_FALSE(handed.back().visible);
    CHECK_FALSE(f.session->subtitleState().visible);
    CHECK(f.session->subtitleState().selected == -1);

    REQUIRE(f.session->stop(f.error));
}

namespace {

// A producer that parks in close() until the test releases it: the attempt's
// teardown is genuinely outstanding (the media close cannot be proven) while the
// frame loop must keep running.
struct ParkedCloseIo : ScriptedMediaIo {
    std::mutex mutex;
    std::condition_variable cv;
    bool released = false;

    void close(player::AttemptKey key) noexcept override {
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [&] { return released; });
        }
        ++closes;
        calls.push_back("close");
        if (publishClosed && key == lastKey) publish(player::IoEvent::Kind::Closed, key);
    }
    void releaseClose() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        cv.notify_all();
    }
};

bool waitTeardown(const media::PlayerSession& session,
                  std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!session.teardown().completed.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

TEST_CASE("back returns control before teardown completes") {
    ParkedCloseIo io;
    io.inventory = mediaInventory();
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(SessionFixture::request(), error));
    int64_t nowNs = steadyNs();
    REQUIRE(session.tick(nowNs));
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);

    // Back: the teardown is started on the attempt's own thread and this call
    // returns long before the media close is proven (the producer is parked).
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(session.beginStop(media::SessionOutcome::UserStop));
    const auto elapsed = std::chrono::steady_clock::now() - began;
    CHECK(elapsed < 500ms);
    CHECK(session.stopping());
    CHECK_FALSE(session.teardown().completed.load());
    CHECK(session.snapshot().phase == media::SessionPhase::Unloading);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Pending);
    // A second Back is reported, never restarted: one attempt, one teardown.
    CHECK_FALSE(session.beginStop(media::SessionOutcome::UserStop));

    // The frame loop keeps servicing this attempt without waiting for it.
    CHECK_FALSE(session.tick(nowNs + 1000000));

    io.releaseClose();
    REQUIRE(waitTeardown(session));
    std::string cleanupError;
    CHECK(session.finishStop(cleanupError));
    CHECK(cleanupError.empty());
    CHECK(session.teardown().durationUs >= 0);
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(fake->unloads == 1); // the unload ran, once, on the attempt's thread
    CHECK(session.hasTerminalSample());
}

TEST_CASE("a stalled link cannot block the frame loop") {
    // The same parked close, timed the way the frame loop experiences it: every
    // frame's work returns while the producer owes its acknowledgement.
    ParkedCloseIo io;
    io.inventory = mediaInventory();
    auto adapter = std::make_unique<FakeAdapter>();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(SessionFixture::request(), error));
    int64_t nowNs = steadyNs();
    REQUIRE(session.tick(nowNs));
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);

    REQUIRE(session.beginStop(media::SessionOutcome::UserStop));
    // Ten frames pass while the link never answers. Each one costs its own work
    // and nothing more: no frame waits for the media close.
    const auto began = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 10; ++frame) session.tick(nowNs + (frame + 1) * 1000000LL);
    const auto elapsed = std::chrono::steady_clock::now() - began;
    CHECK(elapsed < 500ms);
    CHECK_FALSE(session.teardown().completed.load()); // still stalled, still running

    io.releaseClose();
    REQUIRE(waitTeardown(session));
    std::string cleanupError;
    CHECK(session.finishStop(cleanupError));
}

// Astra H10 at the publishing seam: the caller (src/main.cpp) checkpoints and
// retires from the SessionSnapshot, so a resume landing reached while the
// attempt is still Starting must not appear there as a verified position -- even
// when it is past 95% of the clip, which is what made a failed resume look
// watched.
TEST_CASE("m3 session a resume landing before PLAYING is never a verified position") {
    SessionFixture f(startDecisionConfig());
    f.fake->reportPlayingObserved = false; // Play accepted, PLAYING never raised
    REQUIRE(f.session->open(SessionFixture::request(), f.error));
    f.session->tick(f.nowNs);
    f.nowNs += 1000000;
    REQUIRE(f.session->snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    // The viewer accepts a resume at a saved 37.9 s of the 40 s clip.
    REQUIRE(f.session->continueOpen(37'900'000'000LL));
    // The resume segment presents a frame at 38.1 s: past the 95% threshold.
    f.io.pushVideo(0, 37'900'000'000LL);
    f.io.pushAudio(1, 37'900'000'000LL);
    f.io.pushVideo(0, 38'100'000'000LL);
    for (int i = 0; i < 100; ++i) {
        f.session->tick(f.nowNs);
        f.nowNs += 1000000;
    }
    // The picture landed and is published as observed...
    REQUIRE(f.session->snapshot().hasLanding);
    CHECK(f.session->snapshot().hasObservedPosition);
    CHECK(f.session->snapshot().landingNs >= 38'000'000'000LL);
    // ...but the attempt is not playing and the position is not checkpoint
    // eligible, so the caller cannot persist it or retire the item.
    CHECK(f.session->snapshot().phase != media::SessionPhase::Playing);
    CHECK_FALSE(f.session->snapshot().positionVerified);
    CHECK_FALSE(f.session->snapshot().hasPosition);
    CHECK(f.session->snapshot().positionNs == 0);

    // The resumed segment fails on the pipeline's own evidence (the live
    // never-PLAYING deadline is the same failure after a real-clock wait, which
    // test_playback_core.cpp's landing case drives with an injected clock).
    f.fake->feedFails = true;
    f.io.pushVideo(0, 38'200'000'000LL);
    REQUIRE(f.tickUntilTerminal());
    CHECK(f.session->snapshot().phase == media::SessionPhase::Terminal);
    CHECK(f.session->snapshot().outcome == media::SessionOutcome::Failed);
    // The failure keeps the snapshot exactly as ineligible as it was.
    CHECK_FALSE(f.session->snapshot().positionVerified);
    CHECK_FALSE(f.session->snapshot().hasPosition);
    CHECK(f.session->snapshot().positionNs == 0);
}
