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
    bool loadOk = true, unloadOk = true, eosOk = true, hdrOk = true;
    // The firmware's LOADCOMPLETED path submits Play and observes PLAYING;
    // these two flags let a test report one without the other.
    bool reportPlayAccepted = true;
    bool reportPlayingObserved = true;
    // Presentation evidence: publish one frame per accepted video packet
    // until frameBudget is used up, then freeze (sticky flags stay set).
    bool publishFrames = true;
    size_t frameBudget = 1000000;
    size_t framesPublished = 0;
    // Force the presentation PTS the pipeline publishes (INT64_MIN = the
    // packet's own PTS): a scripted lie about where the segment presents.
    int64_t forcedPresentationNs = INT64_MIN;
    bool settleEos = true;
    bool errorOnEos = false;
    bool bufferFullForever = false;
    int feedFailAfter = -1;
    // Backpressure after N accepted packets: the demux never reaches EOF, so
    // the attempt stays Playing while callbacks keep arriving.
    int refuseAfterAccepted = -1;
    // Scripted callback activity independent of feeding: the firmware can
    // deliver FRAMEREADY while no packet is accepted.
    mutable uint64_t framesPerPoll = 0;
    std::vector<int> fedStreams;
    std::vector<player::StreamKind> fedKinds;
    std::string firstVideoBytes;
    std::string hdrPayload;
    player::LoadSpec lastSpec;
    mutable player::PipelineStats st;
    int loads = 0, plays = 0, unloads = 0, eosCalls = 0;
    uint64_t requests = 0;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        lastSpec = spec;
        if (!loadOk) { error = "refused"; return false; }
        st.loaded = true;
        st.playAccepted = reportPlayAccepted;
        st.playingObserved = reportPlayingObserved;
        st.generation = 1;
        return true;
    }
    player::FeedResult feed(const player::Packet& p) override {
        if (bufferFullForever) return player::FeedResult::BufferFull;
        if (refuseAfterAccepted >= 0 && (int)fedKinds.size() >= refuseAfterAccepted)
            return player::FeedResult::BufferFull;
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
            st.presentationPtsNs =
                forcedPresentationNs != INT64_MIN ? forcedPresentationNs : p.ptsNs;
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
    bool setHdrInfo(const std::string& payload) override {
        hdrPayload = payload;
        return hdrOk;
    }
    // EosTracker: reserve an id before the ABI call, settle exactly that one.
    bool pushEos() override {
        ++eosCalls;
        if (!eosOk) return false;
        st.eosRequested = ++requests;
        st.eosPending = st.eosRequested;
        st.eosPendingGeneration = st.generation;
        st.endOfStream += 1;
        if (!settleEos) return true; // reserved, still draining
        st.eosCompleted = st.eosRequested;
        st.eosSettledRequest = st.eosRequested;
        st.eosSettledGeneration = st.generation;
        st.eosPending = 0;
        st.eosSettled = true;
        if (errorOnEos) { // a decoder error racing the EOS completion
            st.errors += 1;
            st.lastError = "decoder error";
            st.firstError = "decoder error";
        }
        return true;
    }
    void armSeek() override {}
    player::PipelineStats stats() const override {
        if (framesPerPoll > 0) {
            st.frameReady += framesPerPoll;
            if (forcedPresentationNs != INT64_MIN) {
                st.hasPresentationPts = true;
                st.presentationPtsNs = forcedPresentationNs;
            }
        }
        return st;
    }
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

TEST_CASE("m3 core fails loudly on pipeline refusal and separates cleanup failure") {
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
    std::string cleanupError;
    CHECK_FALSE(core.stop(cleanupError));
    CHECK(cleanupError.find("unload") != std::string::npos);
    // The teardown result is separate: it never rewrites the playback outcome.
    CHECK(core.snapshot().state == player::CoreState::Done);
    CHECK(core.snapshot().error.empty());
}

TEST_CASE("m3 route never selects a commentary track as the programme") {
    player::StreamInfo dts = audioStream(1, "dts");
    dts.profile = 61; // DTS-HD MA + X, demuxed as plain "dts"
    dts.role = player::StreamRole::Main;
    player::StreamInfo commentary = audioStream(2, "eac3");
    commentary.role = player::StreamRole::Commentary;
    commentary.commentary = true;
    const std::vector<player::StreamInfo> inventory = {
        videoStream(0, "h264", "avc1"), dts, commentary};

    // The E-AC3 commentary outranks core DTS on codec name alone; programme
    // eligibility decides first, so it must never become the programme.
    const player::RoutePlan plan = player::planPlaybackRoute(inventory, 60000000000);
    REQUIRE(plan.playable());
    CHECK(plan.audio.streamIndex == 1);
    CHECK(plan.audio.sourceCodec == "dts");
    CHECK(plan.audio.wireCodec == "DTSX");
    CHECK(plan.audio.optInfoJson.find("dtsInfo") != std::string::npos);
    REQUIRE(plan.audioCandidates.size() == 2);
    CHECK(plan.audioCandidates[1].role == player::StreamRole::Commentary);
    CHECK(plan.audioCandidates[1].supported); // still offered, never auto-picked

    // An explicit choice of the commentary routes it: the viewer asked.
    const player::RoutePlan chosen = player::planPlaybackRoute(inventory, 60000000000, 2);
    REQUIRE(chosen.playable());
    CHECK(chosen.audio.streamIndex == 2);

    // A file whose only routable track is flagged requires an explicit
    // choice instead of silently playing the commentary.
    const player::RoutePlan onlyFlagged = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), commentary}, 60000000000);
    CHECK(onlyFlagged.disposition == player::RouteDisposition::AudioChoiceRequired);
    CHECK_FALSE(onlyFlagged.playable());
    CHECK(onlyFlagged.audio.streamIndex == -1);
}

TEST_CASE("m3 route declares DTS profile 61 as DTSX and plain DTS as DTS") {
    player::StreamInfo dtsx = audioStream(1, "dts");
    dtsx.profile = 61;
    const player::RoutePlan x = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), dtsx}, 1000000000);
    REQUIRE(x.playable());
    CHECK(x.audio.wireCodec == "DTSX");

    player::StreamInfo core = audioStream(1, "dts");
    const player::RoutePlan plain = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), core}, 1000000000);
    REQUIRE(plain.playable());
    CHECK(plain.audio.wireCodec == "DTS");

    // Profile-aware ranking: DTS:X beats E-AC3 as a programme track.
    player::StreamInfo eac3 = audioStream(2, "eac3");
    const player::RoutePlan ranked = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), eac3, dtsx}, 1000000000);
    REQUIRE(ranked.playable());
    CHECK(ranked.audio.streamIndex == 1);
}

TEST_CASE("m3 route refuses audio that reports no channels") {
    player::StreamInfo silent = audioStream(1, "aac");
    silent.channels = 0; // nothing the pipeline could declare playable
    const player::RoutePlan plan = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), silent}, 1000000000);
    CHECK(plan.disposition == player::RouteDisposition::Unsupported);
    CHECK_FALSE(plan.playable());
    CHECK(plan.error.find("channels") != std::string::npos);
    REQUIRE(plan.audioCandidates.size() == 1);
    CHECK_FALSE(plan.audioCandidates[0].supported);
}

TEST_CASE("m3 core never reports Playing without an accepted Play") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.reportPlayAccepted = false; // PLAYING observed, Play never accepted
    adapter.reportPlayingObserved = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 100000000; // 100 ms
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("Play") != std::string::npos);
    CHECK(core.snapshot().state != player::CoreState::Playing);
    CHECK(core.snapshot().fedVideo == 0); // nothing fed before Play acceptance
    CHECK(adapter.fedKinds.empty());
    CHECK(ticks < 500);
}

TEST_CASE("m3 core rejects a seek whose new segment presents the old position") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-long-aac.mkv"), error)); // ~20 s
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 100000000; // 100 ms of active playback
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    // The demux seek runs, but the pipeline keeps presenting PTS 0: a newer
    // frame count is not evidence that a 15 s seek landed.
    adapter.forcedPresentationNs = 0;
    REQUIRE(core.seek(15000000000LL, error));
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition); // not checkpoint eligible
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("land") != std::string::npos);
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK(core.snapshot().requestedStartNs == 15000000000LL);
}

TEST_CASE("m3 core diagnoses frozen media time while frame callbacks continue") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    // 20 s of frame callbacks with a presentation that never advances: the
    // exact review scenario. Backpressure keeps the attempt Playing.
    adapter.refuseAfterAccepted = 1;
    adapter.publishFrames = false;
    adapter.framesPerPoll = 1;
    adapter.forcedPresentationNs = 1000000000; // every callback claims 1 s
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.presentationStallTimeoutNs = 50000000; // 50 ms
    cfg.stallTimeoutNs = 50000000;
    cfg.feed.maxFeedAheadNs = 60LL * 1000 * 1000 * 1000;
    player::PlaybackCore core(demux, adapter, cfg);
    REQUIRE(core.start({}, error));
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("media time") != std::string::npos);
    CHECK(core.snapshot().firstFrameSeen); // callbacks were arriving
    CHECK(ticks < 500);
}

TEST_CASE("m3 core reports a decoder error during Draining as Failed, never Done") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.errorOnEos = true; // EOS settles, then the decoder reports an error
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed ||
               core.snapshot().state == player::CoreState::Done;
    }, 20000);
    CHECK(adapter.eosCalls == 1);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().state != player::CoreState::Done);
    CHECK(core.snapshot().error.find("decoder error") != std::string::npos);
}

TEST_CASE("m3 core never guesses HDR for a stream with no colour metadata") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-hdr10.mkv"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    CHECK(core.start({}, error));
    // Unknown stays unknown: no transfer characteristics means no HDR claim.
    CHECK(adapter.hdrPayload.empty());
    CHECK_FALSE(core.snapshot().hdr.metadataPreserved);
    CHECK_FALSE(core.snapshot().hdr.signallingAccepted);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value());
}

TEST_CASE("m3 core fails the route when HDR signalling is refused") {
    player::Demuxer demux;
    std::string error;
    // HDR10 HEVC: the MP4 actually carries transfer=PQ + content light, so the
    // route must declare it (the .mkv fixture has no colour metadata at all).
    REQUIRE(demux.open(fixture("spike-hdr10.mp4"), error));
    RecordingAdapter adapter;
    adapter.hdrOk = false; // the pipeline refuses setHdrInfo
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    const bool startedHdr = core.start({}, error);
    CAPTURE(error);
    CHECK_FALSE(startedHdr);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("HDR") != std::string::npos);
    CHECK(adapter.fedKinds.empty()); // refused before any packet was fed
}

TEST_CASE("m3 core keeps four independent HDR evidence levels") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-hdr10.mp4"), error));
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    const bool startedLevels = core.start({}, error);
    CAPTURE(error);
    REQUIRE(startedLevels);
    CHECK(adapter.hdrPayload.find("\"HDR10\"") != std::string::npos);
    CHECK(core.snapshot().hdr.metadataPreserved);    // route carries the metadata
    CHECK(core.snapshot().hdr.signallingAccepted);   // setHdrInfo accepted it
    CHECK_FALSE(core.snapshot().hdr.decodingObserved);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value()); // never inferred
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);
    CHECK(core.snapshot().hdr.decodingObserved);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value());
}

TEST_CASE("m3 core refuses a seek while draining") {
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(fixture("spike-clear.mkv"), error));
    RecordingAdapter adapter;
    adapter.settleEos = false; // EOS reserved, still draining
    FakeClock clock;
    player::PlaybackCore core(demux, adapter, clock.config());
    REQUIRE(core.start({}, error));
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Draining;
    }, 5000);
    REQUIRE(core.snapshot().state == player::CoreState::Draining);
    CHECK_FALSE(core.seek(1000000000, error));
    CHECK(error.find("draining") != std::string::npos);
}
