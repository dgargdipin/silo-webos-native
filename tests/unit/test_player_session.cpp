#include <doctest.h>

#include <string>

#include "media/player_session.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

// Records exactly what the session submitted; owns no behavior the session
// is allowed to assume (no invented presentation, no auto-success).
struct FakeAdapter : player::PipelineAdapter {
    int loads = 0, feeds = 0, unloads = 0, plays = 0, pauses = 0, flushes = 0, arms = 0;
    int eosCalls = 0;
    uint64_t requests = 0;
    bool loadOk = true, playOk = true, pauseOk = true, unloadOk = true, flushOk = true;
    bool eosOk = true;
    bool reportPlayAccepted = true;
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
        st.playingObserved = true;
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
    bool play() override { ++plays; st.playingObserved = true; return playOk; }
    bool pause() override { ++pauses; return pauseOk; }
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

} // namespace

TEST_CASE("m3 session opens a fixture through the planned route") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));

    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    req.startPositionNs = 500000000;
    req.windowId = "wayland-window";
    std::string error;
    REQUIRE(session.open(req, error));
    CHECK(fake->loads == 1);
    CHECK(fake->plays == 0); // initial Play belongs to the ADAPTER load path
    CHECK(fake->lastSpec.videoCodec == "H264");
    CHECK(fake->lastSpec.audioCodec == "AAC");
    CHECK(fake->lastSpec.needAudio);
    CHECK(fake->lastSpec.windowId == "wayland-window");
    CHECK(fake->lastSpec.ptsToDecodeNs == 500000000);
    CHECK(fake->lastSpec.fpsRate > 0);
    CHECK(session.snapshot().videoStream == session.route().videoStreamIndex);
    CHECK(session.snapshot().audioStream == session.route().audio.streamIndex);
    CHECK(session.snapshot().durationNs > 0);
    CHECK_FALSE(session.snapshot().hasPosition); // requested != observed
}

TEST_CASE("m3 session fails fast without loading the pipeline") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("definitely-not-here.mkv");
    std::string error;
    CHECK_FALSE(session.open(req, error));
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK_FALSE(session.snapshot().error.empty());
    CHECK(fake->loads == 0); // no pipeline work for an unreadable source
}

TEST_CASE("m3 session transport transitions and refusals are explicit") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));
    int64_t now = 0;
    for (int i = 0; i < 100 && session.snapshot().state != media::SessionState::Playing; ++i) {
        session.tick(now);
        now += 1000000;
    }
    REQUIRE(session.snapshot().state == media::SessionState::Playing);

    REQUIRE(session.pause());
    CHECK(session.snapshot().state == media::SessionState::Paused);
    CHECK(session.tick(now) == false); // paused: not playing
    REQUIRE(session.seekToNs(1000000000));
    CHECK(fake->flushes == 1);
    CHECK(fake->arms == 1);
    CHECK(session.snapshot().requestedPositionNs == 1000000000);

    // A play request is only admissible from Paused: refused, not reported
    // as success, in any other phase.
    CHECK_FALSE(session.play());
    CHECK(session.snapshot().phase == media::SessionPhase::Seeking);
    fake->flushOk = false;
    CHECK_FALSE(session.seekToNs(0));
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().error.find("flush") != std::string::npos);

    // Cleanup success is observed (unload returned true), and a failed
    // playback is not rewritten into a natural stop by teardown.
    REQUIRE(session.stop(error));
    CHECK(fake->unloads == 1);
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().state == media::SessionState::Failed);
}

TEST_CASE("m3 session unload failure is reported") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));
    fake->unloadOk = false;
    CHECK_FALSE(session.stop(error));
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Failed);
    CHECK(session.snapshot().cleanupError.find("unload") != std::string::npos);
    // The playback had no error of its own: teardown must not invent one.
    CHECK(session.snapshot().error.empty());
    CHECK(session.snapshot().outcome == media::SessionOutcome::UserStop);
}

TEST_CASE("m3 session plays the whole fixture and settles EOS") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));

    int64_t now = 0;
    int calls = 0;
    while (calls < 20000 && session.snapshot().state != media::SessionState::Stopped) {
        session.tick(now);
        now += 1000000;
        ++calls;
    }
    CHECK(calls < 20000); // bounded work per tick, no spin
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().outcome == media::SessionOutcome::NaturalEnd);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Pending);
    CHECK(session.snapshot().state == media::SessionState::Stopped);
    CHECK(fake->eosCalls == 1);              // completion came from settled EOS
    CHECK(session.snapshot().firstFrameSeen);
    CHECK(session.snapshot().hasPosition);   // published from a video packet
    CHECK(session.snapshot().positionVerified);
    CHECK(fake->feeds > 0);

    // The only teardown path resolves the owed unload and keeps the outcome.
    REQUIRE(session.stop(error));
    CHECK(fake->unloads == 1);
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(session.snapshot().outcome == media::SessionOutcome::NaturalEnd);
}

TEST_CASE("m3 session backs off on BufferFull and fails on real refusal") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));

    fake->refuseNext = 3;
    int64_t now = 0;
    for (int i = 0; i < 10; ++i) { session.tick(now); now += 1000000; }
    CHECK(session.snapshot().state == media::SessionState::Playing);
    CHECK(session.snapshot().error.empty());
    CHECK(session.snapshot().refused > 0);

    fake->feedFails = true;
    for (int i = 0; i < 10; ++i) { session.tick(now); now += 1000000; }
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("refused") != std::string::npos);
}

TEST_CASE("m3 session refuses an unplayable route without starting the pipeline") {
    // spike-truehd.mkv carries a single TrueHD track with no pipeline route
    // and no alternative: the session must refuse, not substitute or play.
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-truehd.mkv");
    std::string error;
    CHECK_FALSE(session.open(req, error));
    CHECK(fake->loads == 0);
    CHECK(session.snapshot().audioStream == -1);
    CHECK(session.snapshot().disposition == player::RouteDisposition::Unsupported);
    CHECK(session.snapshot().error.find("truehd") != std::string::npos);
    CHECK(session.snapshot().state == media::SessionState::Failed);
}

TEST_CASE("m3 session refuses a second open instead of resetting the attempt") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));
    const uint64_t attempt = session.snapshot().attempt;
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);

    std::string secondError;
    CHECK_FALSE(session.open(req, secondError));
    CHECK(secondError == "session already open");
    CHECK(fake->loads == 1); // no pipeline work for a refused open
    CHECK(session.snapshot().attempt == attempt);
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);
}

TEST_CASE("m3 session admits transport only in its phase") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));

    // Load completed, so the attempt is Starting: neither a pause nor a
    // second play is admissible yet.
    CHECK_FALSE(session.pause());
    CHECK_FALSE(session.play());
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);

    int64_t now = 0;
    while (session.snapshot().phase != media::SessionPhase::Playing && now < 100000000LL) {
        session.tick(now);
        now += 1000000;
    }
    REQUIRE(session.snapshot().phase == media::SessionPhase::Playing);
    REQUIRE(session.pause());
    CHECK(session.snapshot().phase == media::SessionPhase::Paused);
    REQUIRE(session.play());
    CHECK(session.snapshot().phase == media::SessionPhase::Playing);

    // A seek is admitted and publishes Seeking until the new segment lands.
    REQUIRE(session.seekToNs(1000000000));
    CHECK(session.snapshot().phase == media::SessionPhase::Seeking);
    CHECK_FALSE(session.snapshot().positionVerified); // not checkpoint eligible
    while (session.snapshot().phase == media::SessionPhase::Seeking &&
           now < 2000000000LL) {
        session.tick(now);
        now += 1000000;
    }
    CHECK(session.snapshot().phase == media::SessionPhase::Playing);
    CHECK(session.snapshot().hasLanding);
    CHECK(session.snapshot().positionVerified);

    // Choosing an audio track is not an available operation here.
    CHECK_FALSE(session.chooseAudio(1));
    CHECK(fake->loads == 1);
}

TEST_CASE("m3 session reports a decoder error during drain as failure, not natural end") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    fake->errorOnEos = true;
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));

    int64_t now = 0;
    int calls = 0;
    while (session.snapshot().phase != media::SessionPhase::Terminal && calls < 20000) {
        session.tick(now);
        now += 1000000;
        ++calls;
    }
    REQUIRE(session.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("decoder error") != std::string::npos);

    // Teardown resolves the unload but keeps the observed failure.
    REQUIRE(session.stop(error));
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("decoder error") != std::string::npos);
}

TEST_CASE("m3 session refuses to turn a missing Play acceptance into playback") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    fake->reportPlayAccepted = false;
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));
    int64_t now = 0;
    for (int i = 0; i < 100; ++i) {
        session.tick(now);
        now += 1000000;
    }
    CHECK(session.snapshot().phase != media::SessionPhase::Playing);
    CHECK_FALSE(session.snapshot().playAccepted);
    CHECK(fake->feeds == 0);
}
