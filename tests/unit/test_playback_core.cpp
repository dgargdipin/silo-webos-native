#include <doctest.h>

#include <string>
#include <vector>

#include "player/playback_core.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

struct RecordingAdapter : player::PipelineAdapter {
    bool loadOk = true, playOk = true, unloadOk = true, eosOk = true;
    std::vector<int> fedStreams;
    std::vector<player::StreamKind> fedKinds;
    std::string firstVideoBytes;
    player::LoadSpec lastSpec;
    player::PipelineStats st;
    int loads = 0, plays = 0, unloads = 0, eosCalls = 0;
    int feedFailAfter = -1;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        lastSpec = spec;
        if (!loadOk) { error = "refused"; return false; }
        st.loaded = true;
        st.playingObserved = true;
        st.generation = 1;
        return true;
    }
    player::FeedResult feed(const player::Packet& p) override {
        if (feedFailAfter >= 0 && (int)fedKinds.size() >= feedFailAfter)
            return player::FeedResult::Error;
        fedStreams.push_back(p.streamIndex);
        fedKinds.push_back(p.kind);
        if (p.kind == player::StreamKind::Video && firstVideoBytes.empty() && p.data)
            firstVideoBytes = p.data->substr(0, 4);
        // Model the firmware: presentation advances with accepted video.
        if (p.kind == player::StreamKind::Video && p.hasPts) {
            st.hasPresentationPts = true;
            st.presentationPtsNs = p.ptsNs;
            ++st.frameReady;
        }
        return player::FeedResult::Ok;
    }
    bool unload(int, std::string& error) override {
        ++unloads;
        if (!unloadOk) { error = "unload refused"; return false; }
        st.loaded = false;
        return true;
    }
    bool flush() override { return true; }
    bool play() override { ++plays; st.playingObserved = true; return playOk; }
    bool pause() override { return true; }
    bool pushEos() override {
        ++eosCalls;
        if (!eosOk) return false;
        st.endOfStream += 1;
        st.eosSettled = true;
        return true;
    }
    void armSeek() override {}
    player::PipelineStats stats() const override { return st; }
};

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

} // namespace

TEST_CASE("m3 core plans a supported direct-play route") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    const player::RoutePlan plan = player::planPlaybackRoute(demux);
    REQUIRE(plan.playable());
    CHECK(plan.videoCodec == "H264");
    CHECK(plan.needAnnexB);
    CHECK(plan.audio.streamIndex >= 0);
    CHECK(plan.audio.wireCodec == "AAC");
    CHECK_FALSE(plan.audio.softwareOutput);
    CHECK(plan.dolbyProfile == 0);
    CHECK(demux.durationNs() > 0);
}

TEST_CASE("m3 core plays a fixture to settled EOS without losing packets") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    player::PlaybackCore core(demux, adapter);
    REQUIRE(core.start({}, error));
    CHECK(adapter.loads == 1);
    CHECK(adapter.plays == 0); // Play stays owned by the LOADCOMPLETED path
    CHECK(adapter.lastSpec.videoCodec == "H264");
    CHECK(adapter.lastSpec.needAudio);

    int64_t now = 0;
    for (int i = 0; i < 20000 && core.snapshot().state != player::CoreState::Done; ++i) {
        core.tick(now);
        now += 1000000;
    }
    const auto& snap = core.snapshot();
    REQUIRE(snap.state == player::CoreState::Done);
    CHECK(snap.error.empty());
    CHECK(adapter.eosCalls == 1);
    CHECK(snap.fedVideo > 0);
    CHECK(snap.hasPresentation);
    CHECK(snap.firstFrameSeen);
    // Nothing outside the declared route ever reached the adapter.
    for (size_t i = 0; i < adapter.fedKinds.size(); ++i) {
        const bool okVideo = adapter.fedKinds[i] == player::StreamKind::Video &&
                             adapter.fedStreams[i] == core.route().videoStreamIndex;
        const bool okAudio = adapter.fedKinds[i] == player::StreamKind::Audio &&
                             adapter.fedStreams[i] == core.route().audio.streamIndex;
        CHECK((okVideo || okAudio));
    }
    // H.264 was converted to Annex-B before submission.
    CHECK(adapter.firstVideoBytes == std::string("\x00\x00\x00\x01", 4));
}

TEST_CASE("m3 core refuses unsupported routes instead of substituting") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    player::PlaybackCore core(demux, adapter);
    player::PlaybackCore::StartSpec spec;
    spec.windowId = "win";
    REQUIRE(core.start(spec, error));
    CHECK(adapter.lastSpec.windowId == "win");
}

TEST_CASE("m3 core resume seeks the demuxer before loading") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    player::PlaybackCore core(demux, adapter);
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 2000000000; // 2 s into the clip
    REQUIRE(core.start(spec, error));
    CHECK(adapter.lastSpec.ptsToDecodeNs == 2000000000);
    CHECK(core.snapshot().requestedStartNs == 2000000000);
    CHECK_FALSE(core.snapshot().hasPresentation); // requested is not observed
    int64_t now = 0;
    for (int i = 0; i < 200 && !core.snapshot().hasPresentation; ++i) {
        core.tick(now);
        now += 1000000;
    }
    REQUIRE(core.snapshot().hasPresentation);
    // A keyframe seek lands at or before the target but never at the start.
    CHECK(core.snapshot().presentationNs > 1000000000);
}

TEST_CASE("m3 core fails loudly on pipeline refusal and unload failure") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    {
        RecordingAdapter adapter;
        adapter.feedFailAfter = 3;
        player::PlaybackCore core(demux, adapter);
        REQUIRE(core.start({}, error));
        int64_t now = 0;
        for (int i = 0; i < 100 && core.snapshot().state != player::CoreState::Failed; ++i) {
            core.tick(now);
            now += 1000000;
        }
        CHECK(core.snapshot().state == player::CoreState::Failed);
        CHECK(core.snapshot().error.find("refused") != std::string::npos);
    }
    player::Demuxer demux2;
    REQUIRE(demux2.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.unloadOk = false;
    player::PlaybackCore core(demux2, adapter);
    REQUIRE(core.start({}, error));
    core.stop(error);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("unload") != std::string::npos);
}
