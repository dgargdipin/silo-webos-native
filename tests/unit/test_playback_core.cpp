#include <doctest.h>

#include <string>
#include <vector>

#include "player/playback_core.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

// Models what the firmware reports, never what the core wants to hear: a
// frame counter, a presentation sample that is sticky just like the adapter's,
// and EOS request/settled identity from EosTracker's contract.
struct RecordingAdapter : player::PipelineAdapter {
    bool loadOk = true, unloadOk = true, eosOk = true;
    // Presentation evidence: publish one frame per accepted video packet
    // until frameBudget is used up, then freeze (sticky flags stay set).
    bool publishFrames = true;
    size_t frameBudget = 1000000;
    size_t framesPublished = 0;
    bool bufferFullForever = false;
    int feedFailAfter = -1;
    std::vector<int> fedStreams;
    std::vector<player::StreamKind> fedKinds;
    std::string firstVideoBytes;
    std::string hdrPayload;
    player::LoadSpec lastSpec;
    player::PipelineStats st;
    int loads = 0, plays = 0, unloads = 0, eosCalls = 0;
    uint64_t requests = 0;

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
        if (bufferFullForever) return player::FeedResult::BufferFull;
        if (feedFailAfter >= 0 && (int)fedKinds.size() >= feedFailAfter)
            return player::FeedResult::Error;
        fedStreams.push_back(p.streamIndex);
        fedKinds.push_back(p.kind);
        if (p.kind == player::StreamKind::Video && firstVideoBytes.empty() && p.data)
            firstVideoBytes = p.data->substr(0, 4);
        if (publishFrames && p.kind == player::StreamKind::Video && p.hasPts &&
            framesPublished < frameBudget) {
            ++framesPublished;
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
    // Like the real adapter: the old segment's presentation is invalidated.
    bool flush() override {
        st.hasPresentationPts = false;
        st.presentationPtsNs = -1;
        ++st.generation;
        return true;
    }
    bool play() override { ++plays; st.playingObserved = true; return true; }
    bool pause() override { return true; }
    bool setHdrInfo(const std::string& payload) override { hdrPayload = payload; return true; }
    // EosTracker: reserve an id before the ABI call, settle exactly that one.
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
    void armSeek() override {}
    player::PipelineStats stats() const override { return st; }
};

// One injected monotonic clock for start/seek/resume and tick, started at a
// realistic device epoch (not zero) so unit mistakes cannot hide there.
struct FakeClock {
    int64_t nowNs = 123456789012345;
    player::CoreConfig config() {
        player::CoreConfig cfg;
        cfg.clockNs = [this] { return nowNs; };
        return cfg;
    }
    int64_t step(int64_t by = 1000000) {
        nowNs += by;
        return nowNs;
    }
};

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

player::StreamInfo videoStream(int index, const char* codec, const char* tag) {
    player::StreamInfo s;
    s.index = index;
    s.kind = player::StreamKind::Video;
    s.codecName = codec;
    s.codecTag = tag;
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

// Drives one core until it reaches a terminal state, stepping the shared
// clock by 1 ms per tick.
template <typename Pred>
int runUntil(player::PlaybackCore& core, FakeClock& clock, Pred done, int maxTicks = 20000) {
    int ticks = 0;
    while (ticks < maxTicks && !done()) {
        core.tick(clock.step());
        ++ticks;
    }
    return ticks;
}

} // namespace

TEST_CASE("m3 core plans a supported direct-play route") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    const player::RoutePlan plan = player::planPlaybackRoute(demux);
    REQUIRE(plan.playable());
    CHECK(plan.disposition == player::RouteDisposition::Playable);
    CHECK(plan.videoCodec == "H264");
    CHECK(plan.needAnnexB);
    CHECK(plan.audio.streamIndex >= 0);
    CHECK(plan.audio.wireCodec == "AAC");
    CHECK_FALSE(plan.audio.softwareOutput);
    CHECK(plan.dolbyProfile == 0);
    // Both audio tracks are listed as candidates, none auto-selected away.
    CHECK(plan.audioCandidates.size() == 2);
    CHECK(demux.durationNs() > 0);
}

TEST_CASE("m3 core plays a fixture to settled EOS without losing packets") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    REQUIRE(core.start({}, error));
    CHECK(adapter.loads == 1);
    CHECK(adapter.plays == 0); // Play stays owned by the LOADCOMPLETED path
    CHECK(adapter.lastSpec.videoCodec == "H264");
    CHECK(adapter.lastSpec.needAudio);

    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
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

TEST_CASE("m3 core submits only the selected video and audio from a mixed stream") {
    player::Demuxer demux;
    std::string error;
    // spike-clear.mkv carries two AAC tracks and an SRT subtitle track.
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Done ||
               core.snapshot().state == player::CoreState::Failed;
    });
    REQUIRE(core.snapshot().state == player::CoreState::Done);
    CHECK(core.snapshot().skipped > 0); // the other audio + subtitle packets
    for (int stream : adapter.fedStreams) CHECK(stream != 3); // subtitle
}

TEST_CASE("m3 core resume seeks the demuxer before loading and lands") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 2000000000; // 2 s into the clip
    REQUIRE(core.start(spec, error));
    CHECK(adapter.lastSpec.ptsToDecodeNs == 2000000000);
    CHECK(core.snapshot().requestedStartNs == 2000000000);
    CHECK_FALSE(core.snapshot().hasPresentation); // requested is not observed
    CHECK_FALSE(core.snapshot().firstFrameSeen);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    REQUIRE(core.snapshot().hasLanding);
    // A keyframe seek lands at or before the target but never at the start.
    CHECK(core.snapshot().landingNs > 1000000000);
}

TEST_CASE("m3 core deadlines hold at a realistic monotonic epoch") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    REQUIRE(clock.nowNs > 100000000000000LL);
    player::PlaybackCore core(demux, adapter, clock.config());
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 1000000000;
    REQUIRE(core.start(spec, error));
    // Immediate ticks at the same instant must not be read as elapsed time.
    for (int i = 0; i < 3; ++i) core.tick(clock.nowNs);
    CHECK(core.snapshot().state != player::CoreState::Failed);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
    CHECK(core.snapshot().state == player::CoreState::Done);
}

TEST_CASE("m3 core refuses multiple video tracks and a DV tag without config") {
    {
        const player::RoutePlan plan = player::planPlaybackRoute(
            {videoStream(0, "h264", "avc1"), videoStream(1, "h264", "avc1"),
             audioStream(2, "aac")},
            1000000000);
        CHECK(plan.disposition == player::RouteDisposition::Unsupported);
        CHECK(plan.error.find("multiple video") != std::string::npos);
        CHECK_FALSE(plan.playable());
    }
    for (const char* tag : {"dvhe", "dvh1"}) {
        player::StreamInfo v = videoStream(0, "hevc", tag);
        v.hasDovi = false; // the tag declares DV but no record was parsed
        const player::RoutePlan plan =
            player::planPlaybackRoute({v, audioStream(1, "aac")}, 1000000000);
        CHECK(plan.disposition == player::RouteDisposition::Unsupported);
        CHECK(plan.error.find("Dolby Vision") != std::string::npos);
        CHECK_FALSE(plan.playable());
    }
}

TEST_CASE("m3 core asks for an audio choice instead of substituting a track") {
    const std::vector<player::StreamInfo> inventory = {
        videoStream(0, "h264", "avc1"), audioStream(1, "truehd"), audioStream(2, "aac")};
    const player::RoutePlan ask = player::planPlaybackRoute(inventory, 1000000000);
    CHECK(ask.disposition == player::RouteDisposition::AudioChoiceRequired);
    CHECK_FALSE(ask.playable());
    CHECK(ask.audio.streamIndex == -1); // nothing routed yet
    REQUIRE(ask.audioCandidates.size() == 2);
    CHECK(ask.audioCandidates[0].codec == "truehd");
    CHECK_FALSE(ask.audioCandidates[0].supported);
    CHECK(ask.audioCandidates[1].supported);
    CHECK(ask.audioCandidates[1].wireCodec == "AAC");

    // The explicit choice routes exactly that original track.
    const player::RoutePlan chosen = player::planPlaybackRoute(inventory, 1000000000, 2);
    REQUIRE(chosen.playable());
    CHECK(chosen.audio.streamIndex == 2);
    CHECK(chosen.audio.wireCodec == "AAC");

    // A single unsupported track has no alternative to offer.
    const player::RoutePlan none =
        player::planPlaybackRoute({videoStream(0, "h264", "avc1"), audioStream(1, "truehd")},
                                  1000000000);
    CHECK(none.disposition == player::RouteDisposition::Unsupported);
    CHECK(none.error.find("truehd") != std::string::npos);
}

TEST_CASE("m3 core carries HDR metadata into the route and the HDR payload") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-hdr10plus.mp4"), error));
    const player::RoutePlan plan =
        player::planPlaybackRoute(demux.streams(), demux.durationNs());
    CHECK(plan.videoCodec == "H265");
    CHECK(plan.hdr.colorTransfer == 16); // PQ
    CHECK(plan.hdr.dvCompatibilityId == -1);
    const std::string payload = player::buildHdrInfoPayload(plan.hdr);
    REQUIRE_FALSE(payload.empty());
    CHECK(payload.find("\"HDR10\"") != std::string::npos);
    // No HDR signalling at all means no payload: nothing unobserved is sent.
    CHECK(player::buildHdrInfoPayload(player::HdrMetadata{}).empty());
}

TEST_CASE("m3 core fails a post-conversion oversized packet") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    // Largest raw and converted packet: a cap at the largest RAW size still
    // rejects after conversion, so the check cannot be pre-conversion.
    size_t maxRaw = 0, maxConverted = 0;
    {
        player::Demuxer scan;
        REQUIRE(scan.open(fixture("spike-clear.mkv"), error));
        const player::StreamInfo* v = scan.findStream(player::StreamKind::Video);
        REQUIRE(v != nullptr);
        player::AnnexBConverter converter;
        REQUIRE(converter.open(v->codecName, v->extradata));
        player::Packet p;
        while (scan.readNext(p)) {
            if (p.kind != player::StreamKind::Video) continue;
            player::Packet out;
            REQUIRE(converter.convert(p, out));
            if (p.size() > maxRaw) maxRaw = p.size();
            if (out.size() > maxConverted) maxConverted = out.size();
        }
    }
    REQUIRE(maxConverted > maxRaw);

    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.maxPacketBytes = maxRaw;
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("capacity") != std::string::npos);
}

TEST_CASE("m3 core never reports Done with zero frames") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.publishFrames = false; // EOS settles, but nothing was ever decoded
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    // No presentation means the feed-ahead horizon would stop the feed; widen
    // it so the run reaches its EOS and the completion guard is what decides.
    cfg.feed.maxFeedAheadNs = 60LL * 1000 * 1000 * 1000;
    cfg.firstFrameTimeoutNs = 2000000000; // long enough to reach drain first
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed ||
               core.snapshot().state == player::CoreState::Done;
    }, 500);
    CHECK(adapter.eosCalls >= 1);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("no frame") != std::string::npos);
}

TEST_CASE("m3 core fails when presentation freezes while feeds keep being accepted") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.frameBudget = 2; // two frames, then sticky presentation only
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.stallTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("stalled") != std::string::npos);
    CHECK(ticks < 500);
    CHECK(core.snapshot().firstFrameSeen);
}

TEST_CASE("m3 core fails permanent BufferFull within the first-frame budget") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.bufferFullForever = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.firstFrameTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("first frame") != std::string::npos);
    CHECK(core.snapshot().refused > 0);
    CHECK(ticks < 500); // bounded work per tick, no spin
}

TEST_CASE("m3 core fails a seek that never lands and suspends the deadline when paused") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 50000000; // 50 ms of active playback
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    REQUIRE(core.pause(error));
    REQUIRE(core.seek(500000000, error));
    CHECK_FALSE(core.snapshot().firstFrameSeen); // a seek owes a new frame
    for (int i = 0; i < 500; ++i) core.tick(clock.step()); // 500 ms paused
    CHECK(core.snapshot().state == player::CoreState::Paused);

    adapter.publishFrames = false; // the new segment never presents
    REQUIRE(core.resume(error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("land") != std::string::npos);
}

TEST_CASE("m3 core fails loudly on pipeline refusal and unload failure") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    {
        RecordingAdapter adapter;
        adapter.feedFailAfter = 3;
        FakeClock clock;
        player::PlaybackCore core(demux, adapter, clock.config());
        REQUIRE(core.start({}, error));
        runUntil(core, clock, [&] {
            return core.snapshot().state == player::CoreState::Failed;
        }, 100);
        CHECK(core.snapshot().state == player::CoreState::Failed);
        CHECK(core.snapshot().error.find("refused") != std::string::npos);
    }
    player::Demuxer demux2;
    REQUIRE(demux2.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.unloadOk = false;
    FakeClock clock;
    player::PlaybackCore core(demux2, adapter, clock.config());
    REQUIRE(core.start({}, error));
    core.stop(error);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("unload") != std::string::npos);
}
