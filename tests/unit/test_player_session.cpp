#include <doctest.h>

#include <string>

#include "media/player_session.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

struct FakeAdapter : player::PipelineAdapter {
    int loads = 0, feeds = 0, unloads = 0, plays = 0, pauses = 0, flushes = 0, arms = 0;
    bool loadOk = true, playOk = true, pauseOk = true, unloadOk = true, flushOk = true;
    player::LoadSpec lastSpec;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        lastSpec = spec;
        if (!loadOk) { error = "fake load"; return false; }
        return true;
    }
    player::FeedResult feed(const player::Packet&) override { ++feeds; return player::FeedResult::Ok; }
    bool unload(int, std::string& error) override {
        ++unloads;
        if (!unloadOk) { error = "fake unload"; return false; }
        return true;
    }
    bool flush() override { ++flushes; return flushOk; }
    bool play() override { ++plays; return playOk; }
    bool pause() override { ++pauses; return pauseOk; }
    bool pushEos() override { return true; }
    void armSeek() override { ++arms; }
    player::PipelineStats stats() const override { return {}; }
};

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

} // namespace

TEST_CASE("m3 session opens a fixture, selects one audio track and loads the pipeline") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));

    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    req.startPositionNs = 500000000;
    std::string error;
    REQUIRE(session.open(req, error));
    CHECK(session.snapshot().state == media::SessionState::Ready);
    CHECK(session.snapshot().videoStream >= 0);
    CHECK(session.snapshot().audioStream >= 0);
    CHECK(session.snapshot().positionNs == 500000000);
    CHECK(fake->loads == 1);
    CHECK(fake->lastSpec.videoCodec == "H264");
    CHECK(fake->lastSpec.audioCodec == "AAC");
    CHECK(fake->lastSpec.needAudio);
    CHECK(fake->lastSpec.ptsToDecodeNs == 500000000);
    CHECK(fake->lastSpec.fpsRate > 0);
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

TEST_CASE("m3 session transport transitions and failures are explicit") {
    player::Demuxer demux;
    auto adapter = std::make_unique<FakeAdapter>();
    FakeAdapter* fake = adapter.get();
    media::PlayerSession session(demux, std::move(adapter));
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    std::string error;
    REQUIRE(session.open(req, error));

    REQUIRE(session.play());
    CHECK(session.snapshot().state == media::SessionState::Playing);
    REQUIRE(session.pause());
    CHECK(session.snapshot().state == media::SessionState::Paused);
    REQUIRE(session.seekToNs(1000000000));
    CHECK(fake->flushes == 1);
    CHECK(fake->arms == 1);
    CHECK(session.snapshot().positionNs == 1000000000);

    // Backend refusals propagate instead of being claimed as success.
    fake->playOk = false;
    CHECK_FALSE(session.play());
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
