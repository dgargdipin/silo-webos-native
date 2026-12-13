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
        st.eosCompleted = st.eosRequested;
        st.eosSettledRequest = st.eosRequested;
        st.eosSettledGeneration = st.generation;
        st.eosPending = 0;
        st.eosSettled = true;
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

    // Backend refusals propagate instead of being claimed as success.
    fake->playOk = false;
    CHECK_FALSE(session.play()); // resume refused
    fake->flushOk = false;
    CHECK_FALSE(session.seekToNs(0));
    CHECK(session.snapshot().state == media::SessionState::Failed);

    REQUIRE(session.stop(error));
    CHECK(fake->unloads == 1);
    CHECK(session.snapshot().state == media::SessionState::Stopped);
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
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("unload") != std::string::npos);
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
    CHECK(session.snapshot().state == media::SessionState::Stopped);
    CHECK(fake->eosCalls == 1);              // completion came from settled EOS
    CHECK(session.snapshot().firstFrameSeen);
    CHECK(session.snapshot().hasPosition);   // published from a video packet
    CHECK(fake->feeds > 0);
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
