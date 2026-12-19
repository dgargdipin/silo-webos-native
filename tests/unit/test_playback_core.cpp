#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../support/scripted_media_io.hpp"
#include "platform/playback_evidence.hpp"
#include "player/playback_core.hpp"
#include "ui/player_hud.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

using testsupport::ScriptedMediaIo;

// Models what the firmware reports, never what the core wants to hear: a
// frame counter, a presentation sample that is sticky just like the adapter's,
// and EOS request/settled identity from EosTracker's contract.
struct RecordingAdapter : player::PipelineAdapter {
    bool loadOk = true, unloadOk = true, eosOk = true, hdrOk = true;
    // A pipeline that refuses the resume Play: no transport is reopened.
    bool playOk = true;
    bool pauseOk = true;
    // When true a resume Play also models an inline genuine PLAYING callback
    // (the hold harness uses this; resume tests that need a later callback keep
    // the default false and call observePlaying() explicitly).
    bool inlinePlayingOnPlay = false;
    // The deferred signalling path: setHdrInfo() stores the payload and the
    // firmware answers later (the real adapter's LOADCOMPLETED dispatch).
    bool hdrDeferred = false;
    // The firmware's LOADCOMPLETED path submits Play; the PLAYING callback is
    // independent observation. Withholding it models a firmware that reports
    // PLAYING later (after accepting Feed) or never.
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
    // Audio is refused while the picture is accepted: a tail that never reaches
    // the decoder, as opposed to one that is simply behind the picture.
    bool refuseAudio = false;
    int feedFailAfter = -1;
    // Backpressure after N accepted packets: the producer never reaches EOF,
    // so the attempt stays Playing while callbacks keep arriving.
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
    int loads = 0, plays = 0, pauses = 0, unloads = 0, eosCalls = 0;
    uint64_t requests = 0;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        lastSpec = spec;
        // The production contract: the declaration travels WITH the Load, so the
        // pipeline declares the picture before it can report LOADCOMPLETED.
        if (!spec.hdrInfoJson.empty()) {
            hdrPayload = spec.hdrInfoJson;
            if (!hdrOk) {
                st.hdrState = player::HdrSignalling::Failed;
                st.lastError = "setHdrInfo failed";
                error = "HDR declaration refused";
                return false;
            }
            st.hdrState = hdrDeferred ? player::HdrSignalling::Pending
                                      : player::HdrSignalling::Accepted;
        }
        if (!loadOk) { error = "refused"; return false; }
        st.loaded = true;
        st.playAccepted = reportPlayAccepted;
        // Accepted Play authorizes decoder input; a PLAYING callback is the
        // separate transport observation.
        st.playing = reportPlayAccepted;
        st.playingObserved = reportPlayingObserved;
        // The same observation, cumulatively: a resume baselines this count.
        if (reportPlayingObserved) ++st.playingCallbacks;
        // A Load is a new pipeline generation (a reload is a new one, not the
        // same one re-used).
        ++st.generation;
        return true;
    }
    player::FeedResult feed(const player::Packet& p) override {
        if (bufferFullForever) return player::FeedResult::BufferFull;
        if (refuseAudio && p.kind == player::StreamKind::Audio)
            return player::FeedResult::BufferFull;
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
    bool play() override {
        ++plays;
        if (!playOk) return false;
        // An ABI acceptance reopens feeding; it is never transport observation.
        st.playAccepted = true;
        st.playing = true;
        if (inlinePlayingOnPlay) {
            st.playingObserved = true;
            ++st.playingCallbacks;
        }
        return true;
    }
    // The firmware raised PLAYING (the genuine observation).
    void observePlaying() {
        st.playingObserved = true;
        ++st.playingCallbacks;
    }
    bool pause() override {
        ++pauses;
        return pauseOk;
    }
    bool setHdrInfo(const std::string& payload) override {
        hdrPayload = payload;
        if (hdrDeferred) {
            st.hdrState = player::HdrSignalling::Pending;
            return true; // stored, not accepted
        }
        st.hdrState = hdrOk ? player::HdrSignalling::Accepted : player::HdrSignalling::Failed;
        if (!hdrOk) st.lastError = "setHdrInfo failed";
        return hdrOk;
    }
    // The deferred firmware call answered later and refused the payload.
    void resolveHdrFailure() {
        st.hdrState = player::HdrSignalling::Failed;
        st.lastError = "setHdrInfo failed";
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
    // The in-place audio codec change a switch needs (accepted unless a test
    // scripts the firmware refusal).
    bool codecOk = true;
    std::vector<std::string> codecChanges;
    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override {
        (void)optInfoJson;
        if (!codecOk) return false;
        codecChanges.push_back(codecName);
        return true;
    }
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

// Inventory entry for an MP4 cover image as the demuxer publishes it: kept at
// its source index, flagged attachedPic and never typed as timed video.
player::StreamInfo artworkStream(int index, const char* codec = "mjpeg") {
    player::StreamInfo s;
    s.index = index;
    s.attachedPic = true;
    s.codecName = codec;
    s.width = 640;
    s.height = 360;
    return s;
}

// The probe inventory a worker publishes for a two-audio-track file.
std::shared_ptr<player::OpenedMedia> mediaInventory() {
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = {videoStream(0, "h264", "avc1"), audioStream(1, "aac"),
                          audioStream(2, "aac")};
    inventory->durationNs = 40000000000LL;
    return inventory;
}

player::AttemptKey attemptKey(uint64_t session = 7, uint64_t segment = 1) {
    player::AttemptKey key;
    key.session = session;
    key.segment = segment;
    return key;
}

// Scripts the producer's handoff: `count` interleaved video/audio packets
// 100 ms apart.
void scriptPackets(ScriptedMediaIo& io, int count, int64_t startNs = 0) {
    for (int i = 0; i < count; ++i) {
        io.pushVideo(0, startNs + i * 100000000LL);
        io.pushAudio(1, startNs + i * 100000000LL);
    }
}

// The same handoff for a clip that ends: the honest EOF watermark follows the
// last packet.
void scriptClip(ScriptedMediaIo& io, int count, int64_t startNs = 0) {
    scriptPackets(io, count, startNs);
    io.publishEndOfInput(io.lastSequence());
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

TEST_CASE("m3 core plans from the published inventory, not from media reads") {
    // The core receives the probe result immutably: the same streams and
    // duration a worker publishes, with no demuxer anywhere in reach.
    const auto inventory = mediaInventory();
    CHECK(player::planPlaybackRoute(inventory->streams, inventory->durationNs).playable());

    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    CHECK(io.prepares == 1);
    REQUIRE(io.selection.has_value());
    CHECK(io.selection->video == 0);
    CHECK(io.selection->audio == 1); // the programme track, never a substitution
    CHECK(io.selection->startNs == 0);
    // The whole ingest is the producer's handoff: the core never opens,
    // probes, reads or seeks media itself.
    CHECK_FALSE(io.called("open"));
}

TEST_CASE("m3 core plays a scripted segment to settled EOS without losing packets") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    CHECK(adapter.loads == 1);
    CHECK(adapter.plays == 0); // Play stays owned by the LOADCOMPLETED path
    CHECK(adapter.lastSpec.videoCodec == "H264");
    CHECK(adapter.lastSpec.needAudio);

    scriptClip(io, 40);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
    const auto& snap = core.snapshot();
    REQUIRE(snap.state == player::CoreState::Done);
    CHECK(snap.error.empty());
    CHECK(adapter.eosCalls == 1);
    CHECK(snap.fedVideo > 0);
    CHECK(snap.fedAudio > 0);
    CHECK(snap.hasPresentation);
    CHECK(snap.firstFrameSeen);
    // Packet conservation: every packet the producer handed off was fed or
    // counted, none vanished.
    CHECK(snap.fedVideo + snap.fedAudio + snap.skipped + snap.stale == 80);
    // Nothing outside the declared route ever reached the adapter.
    for (size_t i = 0; i < adapter.fedKinds.size(); ++i) {
        const bool okVideo = adapter.fedKinds[i] == player::StreamKind::Video &&
                             adapter.fedStreams[i] == core.route().videoStreamIndex;
        const bool okAudio = adapter.fedKinds[i] == player::StreamKind::Audio &&
                             adapter.fedStreams[i] == core.route().audio.streamIndex;
        CHECK((okVideo || okAudio));
    }
    // The producer's bytes reach the pipeline unchanged: this layer does not
    // convert a second time.
    CHECK(adapter.firstVideoBytes == std::string("\x02\x02\x02\x02", 4));
    // Teardown is cancel + one close, and it reports the acknowledged close.
    std::string cleanupError;
    CHECK(core.stop(cleanupError));
    CHECK(cleanupError.empty());
    CHECK(io.cancels == 1);
    CHECK(io.closes == 1);
}

TEST_CASE("m3 core ignores packets from a stale attempt") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    // Evidence the producer produced for a superseded attempt.
    player::Packet stale;
    stale.kind = player::StreamKind::Video;
    stale.streamIndex = 0;
    stale.ptsNs = 1000000000;
    stale.hasPts = true;
    stale.data = std::make_shared<const std::string>(32, '\x07');
    io.pushPacket(std::move(stale), attemptKey(6, 1));

    scriptClip(io, 5);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
    REQUIRE(core.snapshot().state == player::CoreState::Done);
    CHECK(core.snapshot().stale == 1);
    CHECK(core.snapshot().fedVideo == 5);
    // The stale packet never reached the pipeline.
    CHECK(adapter.firstVideoBytes == std::string("\x02\x02\x02\x02", 4));
}

TEST_CASE("m3 core waits for every packet up to the EOF watermark") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    // EOF is published while its last packets are still in the handoff: the
    // core must not finish ahead of media that already left the producer.
    for (int i = 0; i < 3; ++i) io.pushVideo(0, i * 100000000LL);
    const uint64_t watermark = io.lastSequence() + 2;
    io.publishEndOfInput(watermark);
    for (int i = 0; i < 30; ++i) core.tick(clock.step());
    CHECK(adapter.eosCalls == 0);
    CHECK(core.snapshot().state != player::CoreState::Done);

    io.pushVideo(0, 300000000);
    io.pushVideo(0, 400000000);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
    CHECK(core.snapshot().state == player::CoreState::Done);
    CHECK(core.snapshot().fedVideo == 5);
    CHECK(adapter.eosCalls == 1);
}

TEST_CASE("m3 core lands a seek only after the producer acknowledges the new segment") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishSeekCompleted = false; // the seek has not reached the new segment
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 400000000; // 400 ms of active playback
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    REQUIRE(core.seek(2000000000, error));
    CHECK(io.seeks == 1);
    CHECK(io.seekTargetNs == 2000000000);
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);

    // The pipeline flushes and presents from a newer frame count, but the
    // producer never confirmed the new segment: that is not a landing.
    for (int i = 0; i < 20; ++i) core.tick(clock.step());
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK(core.snapshot().state != player::CoreState::Done);

    // The acknowledgement arrives, the new segment's packets follow, and only
    // then does a fresh presentation land.
    io.completeSeek();
    io.pushVideo(0, 2000000000);
    io.pushAudio(1, 2000000000);
    io.pushVideo(0, 2100000000);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    REQUIRE(core.snapshot().hasLanding);
    CHECK(core.snapshot().landingTargetNs == 2000000000);
    CHECK(core.snapshot().landingNs >= 1900000000);
    CHECK(adapter.st.generation > 1); // the flush began a new segment
    CHECK(core.snapshot().hasVerifiedPosition);
}

TEST_CASE("core: a chapter boundary may replay only the same fresh picture") {
    constexpr int64_t target = 2'000'000'000;
    constexpr int64_t first = target + 10'000'000;
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishSeekCompleted = false;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    io.pushVideo(0, first);
    runUntil(core, clock, [&] { return core.snapshot().hasVerifiedPosition; }, 20);
    REQUIRE(core.snapshot().hasVerifiedPosition);
    REQUIRE(core.snapshot().verifiedPositionNs == first);
    const auto retiredKey = core.attemptKey();
    const auto retiredGeneration = core.snapshot().segment;
    const auto priorFrameCount = adapter.st.frameReady;

    REQUIRE(core.seek(target, error));
    REQUIRE(io.seeks == 1);
    REQUIRE(io.seekTargetNs == target);
    const auto segment = core.snapshot().segment;
    REQUIRE(segment != retiredGeneration);
    const auto report = [&](uint64_t generation, uint64_t count, int64_t pts) {
        adapter.st.generation = generation;
        adapter.st.frameReady = count;
        adapter.st.hasPresentationPts = true;
        adapter.st.presentationPtsNs = pts;
        core.tick(clock.step());
    };

    // A producer acknowledgement from the retired attempt key does not open
    // the gate, even if the decoder publishes a new-generation frame.
    io.publish(player::IoEvent::Kind::SeekCompleted, retiredKey);
    report(segment, priorFrameCount + 1, first);
    CHECK_FALSE(core.snapshot().hasLanding);

    // The correct ACK arrives while the adapter reports the retired pipeline.
    // Its callbacks must neither rebind the generation nor raise this
    // generation's frame baseline to an unrelated count.
    io.completeSeek();
    report(retiredGeneration, priorFrameCount + 20, first);
    report(retiredGeneration, priorFrameCount + 21, first);
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    report(segment, priorFrameCount + 1, first); // sticky counter, no fresh callback since setup
    CHECK_FALSE(core.snapshot().hasLanding);

    // A different nearby picture, though fresh, moves farther from the
    // target. It is not the first picture that spans the marker.
    report(segment, priorFrameCount + 2, target + 75'000'000);
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);

    adapter.st.playingObserved = false;
    report(segment, priorFrameCount + 3, first);
    REQUIRE(core.snapshot().hasLanding);
    CHECK(core.snapshot().landingTargetNs == target);
    CHECK(core.snapshot().landingNs == first);
    CHECK_FALSE(core.snapshot().seekPending);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);

    // Later transport and motion from the accepted picture qualify time; the
    // rejected, farther-ahead preroll sample is not a clock baseline.
    adapter.observePlaying();
    report(segment, priorFrameCount + 4, first + 40'000'000);
    REQUIRE(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().verifiedPositionNs == first + 40'000'000);

    // An actually exact position remains an honest no-op. It must not emit a
    // second request or rewrite the identity/target of the real landing above.
    REQUIRE(core.seek(first + 40'000'000, error));
    CHECK(io.seeks == 1);
    CHECK(core.snapshot().segment == segment);
    CHECK(core.snapshot().requestedStartNs == target);
    CHECK(core.snapshot().landingNs == first);
}

TEST_CASE("core: a fresh replay outside the target frame is not a seek landing") {
    constexpr int64_t target = 2'000'000'000;
    constexpr int64_t old = target + 250'000'000;
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    io.pushVideo(0, old);
    runUntil(core, clock, [&] { return core.snapshot().hasVerifiedPosition; }, 20);
    REQUIRE(core.snapshot().verifiedPositionNs == old);

    REQUIRE(core.seek(target, error));
    core.tick(clock.step()); // new producer ACK, and a new decoder generation
    io.pushVideo(0, old);
    core.tick(clock.step());
    core.tick(clock.step());
    REQUIRE(core.snapshot().hasPresentation);
    CHECK(core.snapshot().presentationNs == old);
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);

    io.pushVideo(0, target);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; }, 20);
    REQUIRE(core.snapshot().hasLanding);
    CHECK(core.snapshot().landingNs == target);
}

TEST_CASE("m3 core fails a seek the producer never acknowledges") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishSeekCompleted = false;
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 50000000; // 50 ms of active playback
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);
    REQUIRE(core.seek(1000000000, error));
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Failed; }, 500);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("land") != std::string::npos);
}

TEST_CASE("m3 core reports cancellation as Cancelled, never as a natural end") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 40);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    io.publish(player::IoEvent::Kind::Cancelled, attemptKey());
    core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().cancelled);
    CHECK(core.snapshot().state != player::CoreState::Done);
    CHECK(adapter.eosCalls == 0);
}

TEST_CASE("m3 core reports a producer failure as Failed, never as a natural end") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    io.pushVideo(0, 0);
    core.tick(clock.step());
    io.publishFailed("read failed: truncated stream");
    core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("truncated stream") != std::string::npos);
    CHECK_FALSE(core.snapshot().cancelled);
}

TEST_CASE("m3 core submits only the selected video and audio from a mixed stream") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    // The other audio track is handed off (a producer may publish more than
    // the selection); the core never submits it.
    player::Packet other;
    other.kind = player::StreamKind::Audio;
    other.streamIndex = 2;
    other.ptsNs = 0;
    other.hasPts = true;
    other.data = std::make_shared<const std::string>(16, '\x03');
    io.pushPacket(std::move(other), attemptKey());
    scriptClip(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Done; });
    REQUIRE(core.snapshot().state == player::CoreState::Done);
    CHECK(core.snapshot().skipped == 1);
    for (int stream : adapter.fedStreams) CHECK(stream != 2);
}

TEST_CASE("m3 core resume seeks through the producer before loading and lands") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 2000000000; // 2 s into the clip
    std::string error;
    REQUIRE(core.start(spec, error));
    CHECK(io.selection.has_value());
    CHECK(io.selection->startNs == 2000000000); // the producer positions, not the core
    CHECK(adapter.lastSpec.ptsToDecodeNs == 2000000000);
    CHECK(core.snapshot().requestedStartNs == 2000000000);
    CHECK_FALSE(core.snapshot().hasPresentation); // requested is not observed
    CHECK_FALSE(core.snapshot().firstFrameSeen);

    scriptClip(io, 30, 2000000000);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    REQUIRE(core.snapshot().hasLanding);
    // A keyframe seek lands at or before the target but never at the start.
    CHECK(core.snapshot().landingNs >= 1900000000);
}

TEST_CASE("m3 core deadlines hold at a realistic monotonic epoch") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    REQUIRE(clock.nowNs > 100000000000000LL);
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 1000000000;
    std::string error;
    REQUIRE(core.start(spec, error));
    // Immediate ticks at the same instant must not be read as elapsed time.
    for (int i = 0; i < 3; ++i) core.tick(clock.nowNs);
    CHECK(core.snapshot().state != player::CoreState::Failed);
    scriptClip(io, 30, 1000000000);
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

TEST_CASE("m3 core: a cover image never routes and never hides a real second video") {
    const std::vector<player::StreamInfo> control = {videoStream(0, "h264", "avc1"),
                                                     audioStream(1, "aac")};
    const player::RoutePlan plain = player::planPlaybackRoute(control, 1000000000);
    REQUIRE(plain.playable());

    // A cover image is inventory, not a picture: routing it would configure the
    // firmware for the artwork's codec and 640x360 size.
    const player::RoutePlan onlyArtwork =
        player::planPlaybackRoute({artworkStream(0)}, 1000000000);
    CHECK(onlyArtwork.disposition == player::RouteDisposition::Unsupported);
    CHECK(onlyArtwork.error == "no video stream");

    // Position in the inventory is not evidence of anything: artwork first or
    // last leaves the chosen video stream, codec and resolution unchanged.
    const struct {
        std::vector<player::StreamInfo> streams;
        int videoIndex;
    } orders[] = {
        {{videoStream(0, "h264", "avc1"), audioStream(1, "aac"), artworkStream(2)}, 0},
        {{artworkStream(0), videoStream(1, "h264", "avc1"), audioStream(2, "aac")}, 1},
    };
    for (const auto& order : orders) {
        const player::RoutePlan plan = player::planPlaybackRoute(order.streams, 1000000000);
        REQUIRE(plan.playable());
        CHECK(plan.videoStreamIndex == order.videoIndex);
        CHECK(plan.videoSourceCodec == plain.videoSourceCodec);
        CHECK(plan.videoCodec == plain.videoCodec);
        CHECK(plan.width == plain.width);
        CHECK(plan.height == plain.height);
        CHECK(plan.needAnnexB == plain.needAnnexB);
    }

    // Two real timed pictures are still refused deliberately, artwork or not:
    // silently picking one would feed the wrong picture.
    const player::RoutePlan dual = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), videoStream(1, "h264", "avc1"),
         audioStream(2, "aac"), artworkStream(3)},
        1000000000);
    CHECK(dual.disposition == player::RouteDisposition::Unsupported);
    CHECK(dual.error == "multiple video tracks are not supported");
    CHECK(dual.videoStreamIndex == -1);
    CHECK_FALSE(dual.playable());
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

TEST_CASE("m3 route refuses a malformed Dolby Vision record") {
    // A container without the dvhe/dvh1 tag whose DOVI side-data record could
    // not be parsed used to become hasDovi=false and play as plain HEVC.
    player::StreamInfo hevc = videoStream(0, "hevc", "hvc1");
    hevc.doviRecordMalformed = true;
    const player::RoutePlan plan = player::planPlaybackRoute(
        {hevc, audioStream(1, "aac")}, 60000000000);
    CHECK(plan.disposition == player::RouteDisposition::Unsupported);
    CHECK_FALSE(plan.playable());
    CHECK(plan.error.find("Dolby Vision") != std::string::npos);
}

TEST_CASE("m3 core fails an oversized handed-off packet") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.maxPacketBytes = 128; // the producer hands off a larger packet
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    io.pushVideo(0, 0, 256);
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("capacity") != std::string::npos);
}

TEST_CASE("m3 core never reports Done with zero frames") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.publishFrames = false; // EOS settles, but nothing was ever decoded
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    // No presentation means the feed-ahead horizon would stop the feed; widen
    // it so the run reaches its EOS and the completion guard is what decides.
    cfg.feed.maxFeedAheadNs = 60LL * 1000 * 1000 * 1000;
    cfg.firstFrameTimeoutNs = 2000000000; // long enough to reach drain first
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 10);
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed ||
               core.snapshot().state == player::CoreState::Done;
    }, 500);
    CHECK(adapter.eosCalls >= 1);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("no frame") != std::string::npos);
}

TEST_CASE("m3 core fails when presentation freezes while feeds keep being accepted") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.frameBudget = 2; // two frames, then sticky presentation only
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.stallTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 40);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("stalled") != std::string::npos);
    CHECK(ticks < 500);
    CHECK(core.snapshot().firstFrameSeen);
}

TEST_CASE("m3 core fails permanent BufferFull within the first-frame budget") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.bufferFullForever = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.firstFrameTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 40);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("first frame") != std::string::npos);
    CHECK(core.snapshot().refused > 0);
    CHECK(ticks < 500); // bounded work per tick, no spin
}

TEST_CASE("m3 core resumes a paused seek on a PLAYING callback that follows the resume [qa-f002]") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    REQUIRE(core.snapshot().state == player::CoreState::Playing);

    // QA F002: pause, seek to 1 s, press Play. The pre-pause PLAYING is still
    // the adapter's observation, and it is not evidence about the resume.
    REQUIRE(core.pause(error));
    REQUIRE(core.seek(1000000000, error));
    CHECK(adapter.stats().playingObserved);
    CHECK(adapter.stats().playingCallbacks == 1);

    io.pushVideo(0, 1000000000);
    REQUIRE(core.resume(error));
    CHECK(core.snapshot().state == player::CoreState::Loading);
    // A resume keeps the ordinary startup budget: one second without a PLAYING
    // callback is pending, never a failure.
    for (int i = 0; i < 1000; ++i) core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Loading);
    CHECK(core.snapshot().error.empty());
    // The published resume evidence: baselined before the resume Play, still
    // pending until a later callback proves this transport.
    CHECK(core.snapshot().resumePending);
    CHECK(core.snapshot().resumeCallbackBase == 1);

    // The adapter publishes the genuine callback for the resumed transport.
    adapter.observePlaying();
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().error.empty());
    CHECK_FALSE(core.snapshot().resumePending);
    CHECK(core.snapshot().resumeCallbackBase == 1);
    CHECK(core.snapshot().hasLanding);
    CHECK(core.snapshot().landingTargetNs == 1000000000);
}

TEST_CASE("m3 core resume without a fresh PLAYING callback fails at the startup deadline") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 100000000; // 100 ms, the same budget start() gets
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    REQUIRE(core.snapshot().state == player::CoreState::Playing);

    REQUIRE(core.pause(error));
    io.pushVideo(0, 1000000000);
    REQUIRE(core.resume(error));
    // The pre-pause PLAYING is still the adapter's observation and an accepted
    // resume reopens feeding: neither is transport evidence for the resume.
    CHECK(adapter.stats().playingObserved);
    CHECK(adapter.stats().playAccepted);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("resume") != std::string::npos);
    CHECK(core.snapshot().state != player::CoreState::Playing);
    CHECK(ticks < 500);
}

TEST_CASE("m3 core refused resume keeps the paused attempt and its landable position") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    REQUIRE(core.pause(error));

    adapter.playOk = false; // the firmware refuses the resume Play
    const uint64_t base = core.snapshot().resumeCallbackBase;
    CHECK_FALSE(core.resume(error));
    CHECK(error == "pipeline refused resume");
    // Nothing was baselined and no transport evidence was claimed: the attempt
    // is still Paused and a later resume is still admissible.
    CHECK(core.snapshot().state == player::CoreState::Paused);
    CHECK_FALSE(core.snapshot().resumePending);
    CHECK(core.snapshot().resumeCallbackBase == base);
    adapter.playOk = true;
    REQUIRE(core.resume(error));
    core.tick(clock.step());
    CHECK(core.snapshot().resumePending);
}

TEST_CASE("m3 core treats a repeat seek to the verified position as a no-op [qa-f010]") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    REQUIRE(core.snapshot().state == player::CoreState::Playing);

    const int64_t chapter = 60000000000LL;
    REQUIRE(core.seek(chapter, error));
    io.pushVideo(0, chapter);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    REQUIRE(core.snapshot().hasLanding);
    REQUIRE(core.snapshot().verifiedPositionNs == chapter);
    const int seeks = io.seeks;
    const uint64_t generation = adapter.stats().generation;

    // Selecting the same chapter again while its frame is displayed: the same
    // request, not a new attempt to land.
    REQUIRE(core.seek(chapter, error));
    CHECK(io.seeks == seeks);
    CHECK(adapter.stats().generation == generation);
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().hasLanding);
    CHECK(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().verifiedPositionNs == chapter);
    CHECK(core.snapshot().error.empty());

    // One frame later the position moved on, so the same chapter is a real
    // seek again: it must land instead of timing out while frames advance.
    const int64_t advanced = chapter + 40000000LL;
    io.pushVideo(0, advanced);
    runUntil(core, clock, [&] { return core.snapshot().verifiedPositionNs == advanced; });
    REQUIRE(core.snapshot().verifiedPositionNs == advanced);
    REQUIRE(core.seek(chapter, error));
    CHECK(io.seeks == seeks + 1);
    io.pushVideo(0, chapter);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    CHECK(core.snapshot().hasLanding);
    CHECK(core.snapshot().landingNs == chapter);
    CHECK(core.snapshot().verifiedPositionNs == chapter);
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().error.empty());
}

TEST_CASE("m3 core keeps the new segment's first keyframe across a cached seek [qa-f014]") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);
    const uint64_t fedBefore = core.snapshot().fedVideo;

    // A cached seek: the producer completes it and hands off the new segment's
    // keyframe before this seek call returns, so the packet is already in the
    // handoff when the flush completes.
    player::AttemptKey next = core.attemptKey();
    next.segment++;
    player::Packet keyframe;
    keyframe.kind = player::StreamKind::Video;
    keyframe.streamIndex = 0;
    keyframe.ptsNs = 30000000000LL;
    keyframe.dtsNs = keyframe.ptsNs;
    keyframe.hasPts = true;
    keyframe.hasDts = true;
    keyframe.durationNs = 40000000;
    keyframe.keyFrame = true;
    keyframe.data = std::make_shared<const std::string>(64, '\x02');
    io.pushPacket(std::move(keyframe), next);

    REQUIRE(core.seek(30000000000LL, error));
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; });
    CHECK(core.snapshot().hasLanding);
    // The packet belonged to the new segment: it was fed, not consumed.
    CHECK(core.snapshot().fedVideo == fedBefore + 1);
    CHECK(core.snapshot().presentationNs == 30000000000LL);
    CHECK(core.snapshot().landingNs == 30000000000LL);
}

TEST_CASE("m3 core fails a seek that never lands and suspends the deadline when paused") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 50000000; // 50 ms of active playback
    cfg.startingTimeoutNs = 50000000; // 50 ms for the resumed transport
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    REQUIRE(core.pause(error));
    REQUIRE(core.seek(500000000, error));
    CHECK_FALSE(core.snapshot().firstFrameSeen); // a seek owes a new frame
    for (int i = 0; i < 500; ++i) core.tick(clock.step()); // 500 ms paused
    CHECK(core.snapshot().state == player::CoreState::Paused);

    adapter.publishFrames = false; // the new segment never presents
    io.pushVideo(0, 500000000);
    REQUIRE(core.resume(error));
    // The landing budget stays suspended while the resumed transport is
    // unobserved: an accepted resume is pending (Starting), not playback.
    for (int i = 0; i < 10; ++i) core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Loading);
    CHECK_FALSE(core.snapshot().hasLanding);
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("resume") != std::string::npos);
    CHECK_FALSE(core.snapshot().hasLanding); // never certified without a sample
}

TEST_CASE("m3 core fails loudly on pipeline refusal and separates cleanup failure") {
    {
        ScriptedMediaIo io;
        io.inventory = mediaInventory();
        RecordingAdapter adapter;
        adapter.feedFailAfter = 3;
        FakeClock clock;
        player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
        std::string error;
        REQUIRE(core.start({}, error));
        scriptClip(io, 20);
        runUntil(core, clock, [&] {
            return core.snapshot().state == player::CoreState::Failed;
        }, 100);
        CHECK(core.snapshot().state == player::CoreState::Failed);
        CHECK(core.snapshot().error.find("refused") != std::string::npos);
    }
    {
        ScriptedMediaIo io;
        io.inventory = mediaInventory();
        RecordingAdapter adapter;
        adapter.unloadOk = false;
        FakeClock clock;
        player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
        std::string error;
        REQUIRE(core.start({}, error));
        std::string cleanupError;
        CHECK_FALSE(core.stop(cleanupError));
        CHECK(cleanupError.find("unload") != std::string::npos);
        // The teardown result is separate: it never rewrites the playback
        // outcome.
        CHECK(core.snapshot().state == player::CoreState::Done);
        CHECK(core.snapshot().error.empty());
    }
}

TEST_CASE("m3 core reports a close the producer never acknowledged") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    io.publishClosed = false;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    std::string cleanupError;
    CHECK_FALSE(core.stop(cleanupError));
    CHECK(cleanupError.find("close") != std::string::npos);
    CHECK(io.closes == 1); // asked once, never twice
    CHECK(adapter.unloads == 1); // the pipeline is still unloaded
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

TEST_CASE("m3 route never replaces a lossless default track with its AC-3 companion") {
    // The reproduced P0.8 file: a lossless programme track (ALAC, marked
    // DEFAULT by the container) plus an AC-3 compatibility track. ALAC used to
    // rank 0 and lose to AC-3's 1, so the companion played automatically.
    player::StreamInfo alac = audioStream(1, "alac");
    alac.defaultTrack = true;
    player::StreamInfo ac3 = audioStream(2, "ac3");
    const std::vector<player::StreamInfo> inventory = {
        videoStream(0, "h264", "avc1"), alac, ac3};

    const player::RoutePlan plan = player::planPlaybackRoute(inventory, 60000000000);
    // The intended programme has no route: the viewer chooses, and nothing is
    // routed automatically.
    CHECK(plan.disposition == player::RouteDisposition::AudioChoiceRequired);
    CHECK_FALSE(plan.playable());
    CHECK(plan.audio.streamIndex == -1);
    REQUIRE(plan.audioCandidates.size() == 2);
    CHECK(plan.audioCandidates[0].codec == "alac");
    CHECK(plan.audioCandidates[0].defaultTrack);
    CHECK_FALSE(plan.audioCandidates[0].supported);
    CHECK(plan.audioCandidates[1].supported); // offered, never auto-selected

    // A PCM default track behaves the same way: no silent demotion.
    player::StreamInfo pcm = audioStream(1, "pcm_s24le");
    pcm.defaultTrack = true;
    const player::RoutePlan pcmPlan =
        player::planPlaybackRoute({videoStream(0, "h264", "avc1"), pcm, ac3}, 60000000000);
    CHECK(pcmPlan.disposition == player::RouteDisposition::AudioChoiceRequired);
    CHECK(pcmPlan.audio.streamIndex == -1);
}

TEST_CASE("m3 route prefers the container's DEFAULT disposition between equal programme tracks") {
    player::StreamInfo first = audioStream(1, "eac3");
    player::StreamInfo second = audioStream(2, "eac3");
    second.defaultTrack = true; // same rank: the container names the programme
    const player::RoutePlan plan = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), first, second}, 60000000000);
    REQUIRE(plan.playable());
    CHECK(plan.audio.streamIndex == 2);

    // DEFAULT never outranks a higher-fidelity programme track: a DEFAULT AC-3
    // companion does not beat E-AC3.
    player::StreamInfo defaultAc3 = audioStream(1, "ac3");
    defaultAc3.defaultTrack = true;
    player::StreamInfo eac3 = audioStream(4, "eac3");
    const player::RoutePlan quality = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), defaultAc3, eac3}, 60000000000);
    REQUIRE(quality.playable());
    CHECK(quality.audio.streamIndex == 4);
}

TEST_CASE("m3 route never treats a visual-impaired track as the programme") {
    player::StreamInfo description = audioStream(1, "eac3");
    description.visualImpaired = true;
    description.role = player::StreamRole::AudioDescription;
    player::StreamInfo programme = audioStream(2, "aac");
    const player::RoutePlan plan = player::planPlaybackRoute(
        {videoStream(0, "h264", "avc1"), description, programme}, 60000000000);
    // E-AC3 outranks AAC on rank, but an audio description is never the
    // programme an automatic selection falls back to.
    REQUIRE(plan.playable());
    CHECK(plan.audio.streamIndex == 2);
    REQUIRE(plan.audioCandidates.size() == 2);
    CHECK(plan.audioCandidates[0].role == player::StreamRole::AudioDescription);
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
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayAccepted = false; // PLAYING observed, Play never accepted
    adapter.reportPlayingObserved = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 100000000; // 100 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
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
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 100000000; // 100 ms of active playback
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);

    // The producer seeks, but the pipeline keeps presenting PTS 0: a newer
    // frame count is not evidence that a 15 s seek landed.
    adapter.forcedPresentationNs = 0;
    REQUIRE(core.seek(15000000000LL, error));
    io.pushVideo(0, 15000000000LL);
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

TEST_CASE("m3 core refuses to certify a short seek whose position did not move") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.landingTimeoutNs = 100000000; // 100 ms of active playback
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().hasPresentation);

    // A 3 s seek: inside the 5 s tolerance of the unchanged position, but the
    // pipeline keeps presenting exactly the pre-seek sample.
    const int64_t before = core.snapshot().presentationNs;
    adapter.forcedPresentationNs = before;
    REQUIRE(core.seek(before + 3000000000LL, error));
    io.pushVideo(0, before + 3000000000LL);
    for (int i = 0; i < 20; ++i) core.tick(clock.step());
    CHECK_FALSE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("land") != std::string::npos);
    CHECK_FALSE(core.snapshot().hasLanding);
}

TEST_CASE("m3 core diagnoses frozen media time while frame callbacks continue") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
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
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 40);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("media time") != std::string::npos);
    CHECK(core.snapshot().firstFrameSeen); // callbacks were arriving
    CHECK(ticks < 500);
}

TEST_CASE("m3 core reports a decoder error during Draining as Failed, never Done") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.errorOnEos = true; // EOS settles, then the decoder reports an error
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 20);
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
    auto inventory = mediaInventory();
    inventory->streams[0] = videoStream(0, "hevc", "hvc1"); // no colour metadata
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    CHECK(core.start({}, error));
    // Unknown stays unknown: no transfer characteristics means no HDR claim.
    CHECK(adapter.hdrPayload.empty());
    CHECK_FALSE(core.snapshot().hdr.sourceMetadata);
    CHECK_FALSE(core.snapshot().hdr.declarationAccepted.has_value());
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value());
}

TEST_CASE("m3 core fails the route when HDR signalling is refused") {
    // HDR10 HEVC: PQ transfer + content light, so the route must declare it.
    auto inventory = mediaInventory();
    player::StreamInfo hdr = videoStream(0, "hevc", "hvc1");
    hdr.colorTransfer = 16;
    hdr.hasContentLight = true;
    hdr.maxCLL = 1000;
    hdr.maxFALL = 400;
    inventory->streams[0] = hdr;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    adapter.hdrOk = false; // the pipeline refuses setHdrInfo
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    const bool startedHdr = core.start({}, error);
    CAPTURE(error);
    CHECK_FALSE(startedHdr);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("HDR") != std::string::npos);
    CHECK(adapter.fedKinds.empty()); // refused before any packet was fed
}

TEST_CASE("m3 core fails a deferred HDR refusal before feeding any packet") {
    // HDR10 HEVC: the route must declare it. The adapter stores the payload
    // (setHdrInfo returns true) and the firmware answer arrives later, exactly
    // like the real LOADCOMPLETED dispatch.
    auto inventory = mediaInventory();
    player::StreamInfo hdr = videoStream(0, "hevc", "hvc1");
    hdr.colorTransfer = 16;
    hdr.hasContentLight = true;
    hdr.maxCLL = 1000;
    hdr.maxFALL = 400;
    inventory->streams[0] = hdr;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    adapter.hdrDeferred = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    // Stored is not accepted, and nothing may be fed while it is pending.
    CHECK(adapter.st.hdrState == player::HdrSignalling::Pending);
    CHECK_FALSE(core.snapshot().hdr.declarationAccepted.has_value());
    scriptPackets(io, 20);
    for (int i = 0; i < 50; ++i) core.tick(clock.step());
    CHECK(adapter.fedKinds.empty());

    // The deferred call is refused: the failure is visible in the same attempt
    // and terminal, still before a single packet was fed.
    adapter.resolveHdrFailure();
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Failed; }, 50);
    CHECK(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("HDR signalling failed") != std::string::npos);
    CHECK(adapter.fedKinds.empty());
    CHECK_FALSE(core.snapshot().hdr.declarationAccepted.has_value());
}

TEST_CASE("m3 core feeds once a deferred HDR declaration is accepted") {
    auto inventory = mediaInventory();
    player::StreamInfo hdr = videoStream(0, "hevc", "hvc1");
    hdr.colorTransfer = 16;
    hdr.hasContentLight = true;
    hdr.maxCLL = 1000;
    hdr.maxFALL = 400;
    inventory->streams[0] = hdr;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    adapter.hdrDeferred = true;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 20);
    for (int i = 0; i < 5; ++i) core.tick(clock.step());
    CHECK(adapter.fedKinds.empty());

    // The firmware accepted the stored payload: feeding is admitted and the
    // evidence says accepted, never assumed from the earlier return value.
    adapter.st.hdrState = player::HdrSignalling::Accepted;
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; }, 50);
    CHECK(core.snapshot().firstFrameSeen);
    CHECK(core.snapshot().hdr.declarationAccepted.value_or(false));
    CHECK(core.snapshot().state == player::CoreState::Playing);
}

TEST_CASE("m3 core keeps four independent HDR evidence levels") {
    auto inventory = mediaInventory();
    player::StreamInfo hdr = videoStream(0, "hevc", "hvc1");
    hdr.colorTransfer = 16;
    hdr.hasContentLight = true;
    hdr.maxCLL = 1000;
    hdr.maxFALL = 400;
    inventory->streams[0] = hdr;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    const bool startedLevels = core.start({}, error);
    CAPTURE(error);
    REQUIRE(startedLevels);
    CHECK(adapter.hdrPayload.find("\"HDR10\"") != std::string::npos);
    CHECK(core.snapshot().hdr.sourceMetadata);    // route carries the metadata
    CHECK(core.snapshot().hdr.declarationAccepted.value_or(false));   // setHdrInfo accepted it
    CHECK_FALSE(core.snapshot().hdr.decodingObserved);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value()); // never inferred
    scriptClip(io, 20);
    runUntil(core, clock, [&] { return core.snapshot().firstFrameSeen; });
    REQUIRE(core.snapshot().firstFrameSeen);
    CHECK(core.snapshot().hdr.decodingObserved);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value());
}

TEST_CASE("m3 core refuses a seek while draining") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.settleEos = false; // EOS reserved, still draining
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptClip(io, 10);
    runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Draining;
    }, 5000);
    REQUIRE(core.snapshot().state == player::CoreState::Draining);
    CHECK_FALSE(core.seek(1000000000, error));
    CHECK(error.find("draining") != std::string::npos);
}

TEST_CASE("m3 core accepted_play_prerolls_before_playing_callback") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false; // Play accepted, no PLAYING yet
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    scriptPackets(io, 10);
    for (int i = 0; i < 20; ++i) core.tick(clock.step());
    const player::CoreSnapshot& snap = core.snapshot();
    // Play acceptance authorizes bounded decoder input without waiting for the
    // PLAYING callback: the attempt prerolls and stays Starting, which is not
    // Playing, and the transport observation remains unset.
    CHECK(snap.state == player::CoreState::Loading);
    CHECK(snap.playAccepted);
    CHECK_FALSE(snap.playingObserved);
    CHECK(snap.fedVideo > 0);
    CHECK(snap.fedAudio > 0);
    CHECK(snap.firstFrameSeen);
    CHECK(snap.state != player::CoreState::Playing);
}

TEST_CASE("m3 core playing_callback_after_first_feed_starts_playback") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false; // PLAYING depends on accepted Feed
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().fedVideo > 0; }, 50);
    REQUIRE(core.snapshot().fedVideo > 0);
    CHECK(core.snapshot().state == player::CoreState::Loading);

    // The firmware reports PLAYING only now, after accepting elementary data.
    adapter.observePlaying();
    for (int i = 0; i < 5; ++i) core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().playingObserved);
    CHECK(core.snapshot().firstFrameSeen);
}

TEST_CASE("m3 core missing_playing_after_feed_times_out") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 100000000; // 100 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));

    scriptPackets(io, 20);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    // Bounded preroll: data was admitted, the attempt never claimed transport,
    // and it failed at the Starting deadline instead of hanging.
    CHECK(core.snapshot().fedVideo > 0);
    CHECK(core.snapshot().error.find("playing") != std::string::npos);
    CHECK(core.snapshot().state != player::CoreState::Playing);
    CHECK(ticks < 500);
}

TEST_CASE("m3 core preroll_eof_cannot_bypass_startup") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 100000000; // 100 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));

    // The clip ends while startup is unresolved: draining would settle the
    // pipeline and report an end the attempt never reached.
    scriptClip(io, 10);
    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().state != player::CoreState::Draining);
    CHECK(core.snapshot().state != player::CoreState::Done);
    CHECK(adapter.eosCalls == 0);
    CHECK(core.snapshot().error.find("playing") != std::string::npos);
    CHECK(ticks < 500);
}

namespace {

// A clip whose music outlives its picture: 25 fps video to 3 s and 60 ms audio
// packets to 5.04 s. No video timestamp can advance the feed horizon after the
// final frame, so the audio tail is paced on its own accepted media.
void scriptMusicTail(ScriptedMediaIo& io) {
    for (int t = 0; t < 5040; t += 20) {
        if (t < 3000 && t % 40 == 0) io.pushVideo(0, t * 1000000LL);
        if (t % 60 == 0) io.pushAudio(1, t * 1000000LL);
    }
}

} // namespace

TEST_CASE("QA a two second music tail drains after the last video frame") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptMusicTail(io);

    bool eof = false;
    const int ticks = runUntil(core, clock, [&] {
        if (!eof && io.packetCount() == 0) {
            io.publishEndOfInput(io.lastSequence());
            eof = true;
        }
        return core.snapshot().state == player::CoreState::Done ||
               core.snapshot().state == player::CoreState::Failed;
    }, 2000);

    const player::CoreSnapshot& snap = core.snapshot();
    REQUIRE(eof);
    CAPTURE(snap.error);
    CAPTURE(snap.presentationNs);
    CAPTURE(snap.eosRequested);
    CHECK(snap.fedVideo == 75);
    CHECK(snap.fedAudio == 84); // the whole tail reached the adapter
    CHECK(snap.state == player::CoreState::Done);
    CHECK(adapter.eosCalls == 1); // completion from settled EOS, not a timeout
    CHECK(ticks < 2000);
}

TEST_CASE("a long audio tail drains to a natural end") {
    // The music outlives the picture by a minute: far longer than the feed-ahead
    // horizon, and longer than the application audio queue can hold. The tail is
    // paced on its own accepted media, so every packet still reaches the decoder
    // and the attempt finishes through the producer's own EndOfInput.
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    for (int t = 0; t < 60000; t += 20) {
        if (t < 3000 && t % 40 == 0) io.pushVideo(0, t * 1000000LL);
        if (t % 60 == 0) io.pushAudio(1, t * 1000000LL);
    }
    int audioPackets = 0;
    for (int t = 0; t < 60000; t += 60) ++audioPackets;

    bool eof = false;
    const int ticks = runUntil(core, clock, [&] {
        if (!eof && io.packetCount() == 0) {
            io.publishEndOfInput(io.lastSequence());
            eof = true;
        }
        return core.snapshot().state == player::CoreState::Done ||
               core.snapshot().state == player::CoreState::Failed;
    }, 5000);

    const player::CoreSnapshot& snap = core.snapshot();
    REQUIRE(eof);
    CAPTURE(snap.error);
    CAPTURE(snap.fedAudio);
    CAPTURE(snap.fedVideo);
    CHECK(snap.state == player::CoreState::Done);
    CHECK(snap.error.empty());
    CHECK(snap.fedVideo == 75);
    CHECK(snap.fedAudio == static_cast<uint64_t>(audioPackets)); // the whole tail
    CHECK(adapter.eosCalls == 1); // a settled EOS, never a watchdog
    CHECK(ticks < 5000);
}

TEST_CASE("a full lane cannot stall the other lane") {
    ScriptedMediaIo io;
    io.perKindLanes = true; // the producer hands off video and audio on their own lanes
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.refuseAudio = true; // the pipeline refuses audio: its queue fills
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.audioLimits.maxPackets = 2; // the audio lane fills at once
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    // The audio lane is already full when the video arrives behind it.
    for (int i = 0; i < 20; ++i) io.pushAudio(1, i * 100000000LL);
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    REQUIRE(core.snapshot().state == player::CoreState::Playing);
    for (int i = 0; i < 20; ++i) io.pushVideo(0, i * 100000000LL);

    const int ticks = runUntil(core, clock,
                               [&] { return core.snapshot().fedVideo >= 20; }, 2000);
    CAPTURE(core.snapshot().fedVideo);
    CAPTURE(core.snapshot().refused);
    CAPTURE(core.snapshot().error);
    CHECK(core.snapshot().fedVideo == 20); // every video packet was read and fed
    CHECK(core.snapshot().state != player::CoreState::Failed);
    CHECK(ticks < 2000);
}

TEST_CASE("a genuine stall still fails bounded with a distinct reason") {
    // No EndOfInput ever becomes visible (the source stalled) and no audio is
    // accepted: the picture runs dry and nothing follows. That is a stall, and it
    // is named as one instead of looking like a finished audio tail.
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.refuseAudio = true;
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.stallTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptMusicTail(io);

    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 2000);

    const player::CoreSnapshot& snap = core.snapshot();
    REQUIRE(snap.state == player::CoreState::Failed);
    CAPTURE(snap.error);
    CHECK(ticks < 2000);
    CHECK(snap.error.find("picture exhausted") != std::string::npos);
    CHECK(snap.error.find("audio tail") == std::string::npos);
    CHECK(adapter.eosCalls == 0);
}

TEST_CASE("m3 core fails an audio tail that stops arriving after the last video frame") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.refuseAudio = true; // no audio packet ever reaches the decoder
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.stallTimeoutNs = 50000000; // 50 ms
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    REQUIRE(core.start({}, error));
    scriptMusicTail(io);
    // The producer's watermark is reached long before the queues are: the tail
    // is queued but never accepted.
    io.publishEndOfInput(io.lastSequence());

    const int ticks = runUntil(core, clock, [&] {
        return core.snapshot().state == player::CoreState::Failed;
    }, 2000);

    const player::CoreSnapshot& snap = core.snapshot();
    REQUIRE(snap.state == player::CoreState::Failed);
    CAPTURE(snap.error);
    // Bounded, and named for the tail rather than the picture the viewer saw.
    CHECK(ticks < 2000);
    CHECK(snap.fedAudio == 0);
    CHECK(snap.error.find("audio tail stalled") != std::string::npos);
    CHECK(adapter.eosCalls == 0);
}

TEST_CASE("m3 core reloads the pipeline for a switch and rolls it back when unproven") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10); // no EOF: the attempt stays Playing
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    runUntil(core, clock, [&] { return core.snapshot().hasVerifiedPosition; });
    REQUIRE(core.snapshot().state == player::CoreState::Playing);
    REQUIRE(core.snapshot().hasVerifiedPosition);
    const int unloads = adapter.unloads;
    const int loads = adapter.loads;
    const uint64_t generation = adapter.st.generation;

    REQUIRE(core.selectAudio(2, error));
    CHECK(core.audioSelection().state == player::AudioSelectionState::Pending);
    CHECK(core.audioSelection().activeIndex == 1);
    // The switch is a reload on this firmware: the in-place codec change is not
    // called, the old pipeline is retired, and a fresh generation is loaded for
    // the requested stream at the captured position.
    CHECK(adapter.codecChanges.empty());
    CHECK(adapter.unloads == unloads + 1);
    CHECK(adapter.loads == loads + 1);
    CHECK(adapter.st.generation > generation);
    CHECK(adapter.lastSpec.audioCodec == "AAC");
    REQUIRE(io.selection.has_value());
    CHECK(io.selection->audio == 2);
    const int64_t captured = io.selection->startNs;
    CHECK(adapter.lastSpec.ptsToDecodeNs == captured);
    CHECK(core.snapshot().segment == adapter.st.generation);
    // The old route is still the committed one: nothing is claimed yet.
    CHECK(core.route().audio.streamIndex == 1);

    // Past the active-playback budget the working track is restored instead of
    // being claimed, and the restoration reloads for the original index.
    clock.step(11000000000LL);
    core.tick(clock.nowNs);
    CHECK(core.audioSelection().state == player::AudioSelectionState::Restoring);
    CHECK(adapter.loads == loads + 2); // one bounded restoration
    REQUIRE(io.selection.has_value());
    CHECK(io.selection->audio == 1);
    CHECK(io.selection->startNs == captured);

    // The restoration proves itself the same way: acknowledged preparation plus
    // the restored track's audio and a fresh picture near the captured position.
    io.pushVideo(0, captured);
    io.pushAudio(1, captured + 20000000LL);
    for (int i = 0; i < 4; ++i) {
        clock.step();
        core.tick(clock.nowNs);
    }
    CHECK(core.audioSelection().state == player::AudioSelectionState::Refused);
    CHECK(core.audioSelection().activeIndex == 1);
    CHECK(core.route().audio.streamIndex == 1);
    CHECK(core.snapshot().state == player::CoreState::Playing);
}

TEST_CASE("m3 core never changes the active route for an unacknowledged switch") {
    // The programme track is E-AC-3, the viewer picks AAC: the codec the
    // pipeline decodes and the route the attempt is committed to are two
    // different facts until the switch proves itself.
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = {videoStream(0, "h264", "avc1"), audioStream(1, "eac3"),
                          audioStream(2, "aac")};
    inventory->durationNs = 40000000000LL;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    scriptPackets(io, 10); // no EOF: the attempt stays Playing
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; });
    runUntil(core, clock, [&] { return core.snapshot().hasVerifiedPosition; });
    REQUIRE(core.route().audio.streamIndex == 1);

    // 21 old-route packets are more than one scheduler wake (16 attempts), so
    // the queue is still loaded when the switch is requested.
    for (int i = 0; i < 21; ++i) io.pushAudio(1, 1000000000LL + i * 20000000LL);
    clock.step();
    core.tick(clock.nowNs);
    REQUIRE(io.packetCount() == 0);
    const uint64_t staleBefore = core.snapshot().stale;
    const uint64_t fedAudioBefore = core.snapshot().fedAudio;
    REQUIRE(fedAudioBefore > 0);

    REQUIRE(core.selectAudio(2, error));
    CHECK(core.audioSelection().state == player::AudioSelectionState::Pending);
    // The pipeline was reloaded for the target; the committed route did not
    // move, and the queued old-route media was dropped with it.
    CHECK(adapter.codecChanges.empty());
    CHECK(adapter.lastSpec.audioCodec == "AAC");
    CHECK(core.route().audio.streamIndex == 1);
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().stale > staleBefore);
    CHECK(core.snapshot().fedAudio == fedAudioBefore);

    // No target audio arrives: the committed route stays the track that is
    // playing and no superseded packet is submitted.
    for (int i = 0; i < 3; ++i) {
        clock.step();
        core.tick(clock.nowNs);
    }
    CAPTURE(core.snapshot().error);
    CHECK(core.snapshot().state == player::CoreState::Playing);
    CHECK(core.snapshot().error.empty());
    CHECK(core.route().audio.streamIndex == 1);
    CHECK(core.snapshot().fedAudio == fedAudioBefore);

    // Proven by the target track's own accepted audio near the captured position
    // plus a fresh picture: now the active route moves.
    REQUIRE(io.selection.has_value());
    const int64_t captured = io.selection->startNs;
    io.pushVideo(0, captured);
    io.pushAudio(2, captured + 20000000LL);
    for (int i = 0; i < 4; ++i) {
        clock.step();
        core.tick(clock.nowNs);
    }
    CHECK(core.audioSelection().state == player::AudioSelectionState::Applied);
    CHECK(core.audioSelection().activeIndex == 2);
    CHECK(core.route().audio.streamIndex == 2);
    CHECK(core.route().audio.wireCodec == "AAC");
    CHECK(core.snapshot().state == player::CoreState::Playing);
}

TEST_CASE("m3 core carries the HDR declaration with the Load, never after it") {
    // The production race: a declaration submitted after Load can lose to an
    // inline LOADCOMPLETED, letting the first Play start an undeclared picture.
    auto inventory = mediaInventory();
    player::StreamInfo hdr = videoStream(0, "hevc", "hvc1");
    hdr.colorTransfer = 16; // PQ
    hdr.hasContentLight = true;
    hdr.maxCLL = 1000;
    hdr.maxFALL = 400;
    inventory->streams[0] = hdr;
    ScriptedMediaIo io;
    io.inventory = inventory;
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));

    // The declaration travelled in the Load spec, and the adapter saw it as
    // part of that Load rather than as a later call.
    CHECK(adapter.lastSpec.hdrInfoJson.find("HDR10") != std::string::npos);
    CHECK(core.snapshot().hdr.declarationSubmitted);
    CHECK(core.snapshot().hdr.declarationAccepted.value_or(false));
    CHECK(core.snapshot().hdr.sourceMetadata);
    // Decoding and the panel mode are separate observations: no frame yet, and
    // nothing observed the display.
    CHECK_FALSE(core.snapshot().hdr.decodingObserved);
    CHECK_FALSE(core.snapshot().hdr.outputModeConfirmed.has_value());
    // Nothing inspects the fed stream, so retention is honestly unknown, not
    // true because a payload existed.
    CHECK_FALSE(core.snapshot().hdr.encodedMetadataRetained);
}

// Astra H10: starting at a saved 37.9 s of a 40 s fixture, Play is accepted and
// a frame arrives at 38.1 s -- past the 95% watched threshold -- while PLAYING
// never does. The core is still Loading, so that frame is a preroll observation,
// never a checkpoint-eligible position; on the startup failure it stays that
// way, and the caller cannot turn a failed resume into a checkpoint or a
// watched state.
TEST_CASE("core: a landing observed before PLAYING cannot become a checkpoint") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory(); // 40 s
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false; // Play accepted, PLAYING withheld
    FakeClock clock;
    player::CoreConfig cfg = clock.config();
    cfg.startingTimeoutNs = 200'000'000; // 200 ms, so the deadline is observable
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, cfg);
    std::string error;
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 37'900'000'000LL;
    REQUIRE(core.start(spec, error));
    scriptPackets(io, 10, 37'900'000'000LL);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; }, 200);
    // The landing is observed, and the attempt is still Loading: the position is
    // not eligible, even though it is past 95% of the duration.
    REQUIRE(core.snapshot().hasLanding);
    CHECK(core.snapshot().state == player::CoreState::Loading);
    CHECK(core.snapshot().landingNs >= 37'900'000'000LL);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().verifiedPositionNs == 0);
    CHECK(core.snapshot().hasPresentation); // observed, just not usable
    // A position past the watched threshold is what makes this dangerous.
    CHECK(core.snapshot().landingNs * 100 >= 40'000'000'000LL * 95);

    runUntil(core, clock,
             [&] { return core.snapshot().state == player::CoreState::Failed; }, 1000);
    REQUIRE(core.snapshot().state == player::CoreState::Failed);
    CHECK(core.snapshot().error.find("playing") != std::string::npos);
    // The failed resume kept the flag cleared: nothing to checkpoint, nothing to
    // retire.
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().verifiedPositionNs == 0);
}

// The same resume, with the genuine PLAYING arriving late: the preroll position
// becomes eligible only once the transport is actually observed.
TEST_CASE("core: a late genuine PLAYING makes the preroll position eligible") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    player::PlaybackCore::StartSpec spec;
    spec.startNs = 37'900'000'000LL;
    REQUIRE(core.start(spec, error));
    scriptPackets(io, 10, 37'900'000'000LL);
    runUntil(core, clock, [&] { return core.snapshot().hasLanding; }, 200);
    REQUIRE(core.snapshot().hasLanding);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);

    // The firmware reports PLAYING for this transport afterwards.
    adapter.observePlaying();
    runUntil(core, clock, [&] { return core.snapshot().state == player::CoreState::Playing; }, 200);
    REQUIRE(core.snapshot().state == player::CoreState::Playing);
    // Now the position is a playable, persistable fact: transport observed.
    CHECK(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().verifiedPositionNs >= 37'900'000'000LL);
    CHECK(core.snapshot().error.empty());
}

TEST_CASE("core: fresh PLAYING cannot promote a foreign-generation preroll picture") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory();
    RecordingAdapter adapter;
    adapter.reportPlayingObserved = false;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    const auto generation = core.snapshot().segment;

    // Delayed stats from a different generation falsely put an unopened film
    // near its end. They must not supply a frame or a clock for this load.
    adapter.st.generation = generation + 1;
    adapter.st.hasPresentationPts = true;
    adapter.st.presentationPtsNs = 38'500'000'000LL;
    adapter.st.frameReady = 1;
    core.tick(clock.step());
    CHECK(core.snapshot().state == player::CoreState::Loading);
    CHECK_FALSE(core.snapshot().hasPresentation);
    CHECK_FALSE(core.snapshot().firstFrameSeen);

    // A genuine PLAYING observation for this generation arrives without a
    // picture. It cannot retroactively turn the foreign snapshot into a seek,
    // playback position, or completion near the end of this film.
    adapter.st.generation = generation;
    adapter.st.hasPresentationPts = false;
    adapter.st.frameReady = 0;
    adapter.observePlaying();
    core.tick(clock.step());
    REQUIRE(core.snapshot().state == player::CoreState::Playing);
    CHECK_FALSE(core.snapshot().hasPresentation);
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    CHECK_FALSE(core.snapshot().firstFrameSeen);

    scriptPackets(io, 10);
    runUntil(core, clock, [&] { return core.snapshot().hasVerifiedPosition; }, 200);
    REQUIRE(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().segment == generation);
    CHECK(core.snapshot().verifiedPositionNs < 1'000'000'000LL);
}

// Astra H9, adapter boundary: a pipeline that reports a position outside the
// file it was fed is a mismatched media-time basis (the container's origin
// reported absolutely, the shape that made a 45 s fixture verify 301.62 s), and
// it may never become a position, a checkpoint or a watched state.
TEST_CASE("core: a presentation outside the attempt's duration is never a position") {
    ScriptedMediaIo io;
    io.inventory = mediaInventory(); // 40 s
    RecordingAdapter adapter;
    FakeClock clock;
    player::PlaybackCore core(io, attemptKey(), io.inventory, adapter, clock.config());
    std::string error;
    REQUIRE(core.start({}, error));
    // The pipeline echoes a container timeline 300 s later: 301.62 s in a 40 s
    // movie, past the 95% watched threshold of a resume check.
    adapter.forcedPresentationNs = 301'620'000'000LL;
    scriptPackets(io, 30);
    runUntil(core, clock, [&] { return core.snapshot().hasPresentation; }, 500);
    REQUIRE(core.snapshot().state == player::CoreState::Playing);
    REQUIRE(core.snapshot().hasPresentation);
    CHECK(core.snapshot().presentationNs == 301'620'000'000LL);
    // Refused as a position, and counted as evidence instead.
    CHECK_FALSE(core.snapshot().hasVerifiedPosition);
    CHECK(core.snapshot().presentationOutOfFile > 0);

    // The control: the same attempt with a presentation inside the file does
    // verify, so the rule is about the value, not about samples being unusual.
    {
        ScriptedMediaIo controlIo;
        controlIo.inventory = mediaInventory();
        RecordingAdapter controlAdapter;
        FakeClock controlClock;
        player::PlaybackCore control(controlIo, attemptKey(), controlIo.inventory, controlAdapter,
                                     controlClock.config());
        std::string controlError;
        REQUIRE(control.start({}, controlError));
        scriptPackets(controlIo, 30);
        runUntil(control, controlClock,
                 [&] { return control.snapshot().hasVerifiedPosition; }, 500);
        REQUIRE(control.snapshot().hasVerifiedPosition);
        CHECK(control.snapshot().verifiedPositionNs < 40'000'000'000LL);
        CHECK(control.snapshot().presentationOutOfFile == 0);
    }
}

// ---- Cushion hold/resume policy ----
//
// Small per-lane limits keep the measured policy (target fill, target/8
// low-water mark, hard cap) reachable with scripted packets: target 400 B,
// low-water 50 B, 40 B packets.
namespace {

constexpr size_t kHoldTargetBytes = 400;
constexpr size_t kHoldCapBytes = 4000;
constexpr size_t kHoldPacketBytes = 40;
constexpr int64_t kHoldStepNs = 10'000'000;

struct HoldHarness {
    ScriptedMediaIo io;
    RecordingAdapter adapter;
    FakeClock clock;
    std::unique_ptr<player::PlaybackCore> core;

    explicit HoldHarness(int64_t holdBudgetNs = 20LL * 1000 * 1000 * 1000) {
        io.inventory = mediaInventory();
        player::CoreConfig cfg = clock.config();
        cfg.videoLimits =
            player::QueueLimits{64, kHoldCapBytes, kHoldTargetBytes};
        cfg.audioLimits = player::QueueLimits{64, kHoldCapBytes, 0};
        cfg.feed.maxAttemptsPerWake = 2;
        cfg.holdBudgetNs = holdBudgetNs;
        adapter.inlinePlayingOnPlay = true;
        core = std::make_unique<player::PlaybackCore>(io, attemptKey(), io.inventory, adapter, cfg);
    }

    void tick() { core->tick(clock.step(kHoldStepNs)); }
};

// Starts playing with a cushion above the target: the first video packet is
// accepted (one observed frame), then the adapter refuses so the queue fills
// while the track is running.
void startPlayingWithCushion(HoldHarness& h) {
    std::string error;
    REQUIRE(h.core->start({}, error));
    REQUIRE(h.core->snapshot().holdReason == player::HoldReason::InitialFill);
    h.adapter.refuseAfterAccepted = 1;
    for (int i = 0; i < 12; ++i)
        h.io.pushVideo(0, i * 40'000'000LL, kHoldPacketBytes);
    for (int i = 0; i < 20; ++i) h.tick();
    const player::CoreSnapshot& snap = h.core->snapshot();
    REQUIRE(snap.state == player::CoreState::Playing);
    REQUIRE(snap.firstFrameSeen);
    REQUIRE(snap.holdReason == player::HoldReason::None);
    REQUIRE(snap.bufferedVideoBytes >= kHoldTargetBytes);
    h.adapter.refuseAfterAccepted = -1;
}

void enterRefilling(HoldHarness& h) {
    runUntil(*h.core, h.clock,
             [&] { return h.core->snapshot().holdReason == player::HoldReason::Refilling; },
             200);
    REQUIRE(h.core->snapshot().holdReason == player::HoldReason::Refilling);
}

} // namespace

TEST_CASE("hold: a brief dip with cushion left does not enter refilling and issues no pause") {
    HoldHarness h;
    startPlayingWithCushion(h);

    // Feed a few packets: the cushion dips below the target but stays well
    // above the low-water mark (target/8).
    for (int i = 0; i < 3; ++i) h.tick();

    const player::CoreSnapshot& snap = h.core->snapshot();
    CHECK(snap.bufferedVideoBytes > kHoldTargetBytes / 8);
    CHECK(snap.holdReason == player::HoldReason::None);
    CHECK(snap.underruns == 0);
    CHECK(h.adapter.pauses == 0);
    CHECK(h.adapter.plays == 0);
    CHECK(snap.state == player::CoreState::Playing);
}

TEST_CASE("hold: exhausting the cushion enters refilling once, pauses once, and resumes once "
          "only after observed progress") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);

    player::CoreSnapshot snap = h.core->snapshot();
    CHECK(snap.underruns == 1);
    CHECK(h.adapter.pauses == 1);
    CHECK(h.adapter.plays == 0);
    CHECK(snap.state == player::CoreState::Playing);

    // Data arrives while the firmware is held: the queue refills past target.
    for (int i = 0; i < 12; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.tick();
    snap = h.core->snapshot();
    CHECK(snap.bufferedVideoBytes >= kHoldTargetBytes);
    CHECK(h.adapter.plays == 1); // one resume issued
    CHECK(h.adapter.pauses == 1); // never a second pause
    // Play admission alone does not clear the hold.
    CHECK(snap.holdReason == player::HoldReason::Refilling);

    // The resumed transport feeds a packet and the adapter observes a frame:
    // only now does the hold clear.
    h.tick();
    snap = h.core->snapshot();
    CHECK(snap.holdReason == player::HoldReason::None);
    CHECK(h.adapter.plays == 1);
    CHECK(h.adapter.pauses == 1);
    CHECK(snap.state == player::CoreState::Playing);
}

TEST_CASE("hold: a seek during refilling invalidates the hold and its fill goal") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);

    // A partial old-segment refill (below the old target).
    for (int i = 0; i < 6; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);
    CHECK(h.core->snapshot().bufferedVideoBytes < kHoldTargetBytes);
    CHECK(h.adapter.plays == 0);

    std::string error;
    REQUIRE(h.core->seek(2'000'000'000LL, error));
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Seeking);
    CHECK(h.adapter.plays == 0); // the old hold does not resume anything
    CHECK(h.adapter.pauses == 1);

    // The old segment's queued bytes are discarded and cannot complete a goal.
    h.tick();
    CHECK(h.core->snapshot().bufferedVideoBytes == 0);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Seeking);
    CHECK(h.adapter.plays == 0);

    // The same byte count as the old partial fill, from the new segment, is
    // still below the invalidated (fresh) target: no resume.
    for (int i = 0; i < 6; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.tick();
    CHECK(h.core->snapshot().bufferedVideoBytes < kHoldTargetBytes);
    CHECK(h.adapter.plays == 0);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Seeking);

    // Reach the new segment's target: one play, and the hold still waits for
    // the landing/progress from the new segment.
    for (int i = 6; i < 12; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.tick();
    CHECK(h.adapter.plays == 1);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Seeking);
    for (int i = 0; i < 5 && h.core->snapshot().holdReason != player::HoldReason::None; ++i)
        h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);
    CHECK(h.core->snapshot().hasLanding);
    CHECK(h.adapter.plays == 1);
    CHECK(h.core->snapshot().state == player::CoreState::Playing);
}

TEST_CASE("hold: a verified short tail near EOF does not enter refilling") {
    HoldHarness h;
    std::string error;
    REQUIRE(h.core->start({}, error));
    h.adapter.refuseAfterAccepted = 1;
    for (int i = 0; i < 12; ++i)
        h.io.pushVideo(0, i * 40'000'000LL, kHoldPacketBytes);
    for (int i = 0; i < 5; ++i) h.tick();
    REQUIRE(h.core->snapshot().firstFrameSeen);
    REQUIRE(h.core->snapshot().bufferedVideoBytes >= kHoldTargetBytes);

    // The producer's end is known and every remaining packet is already in
    // hand: the short tail drains to completion, never to an unreachable target.
    h.adapter.refuseAfterAccepted = -1;
    h.io.publishEndOfInput(h.io.lastSequence());
    const int ticks = runUntil(*h.core, h.clock, [&] {
        return h.core->snapshot().state == player::CoreState::Done ||
               h.core->snapshot().state == player::CoreState::Failed;
    }, 2000);
    const player::CoreSnapshot& snap = h.core->snapshot();
    CHECK(snap.state == player::CoreState::Done);
    CHECK(snap.error.empty());
    CHECK(snap.underruns == 0);
    CHECK(h.adapter.pauses == 0);
    CHECK(ticks < 2000);
}

TEST_CASE("hold: the bounded refill budget expires into a named stop reason") {
    HoldHarness h(3'000'000'000LL); // 3 s wall-clock budget
    startPlayingWithCushion(h);
    enterRefilling(h);

    // No renewed data ever arrives: the hole is named instead of hanging.
    for (int i = 0; i < 50 && h.core->snapshot().state != player::CoreState::Failed; ++i)
        h.core->tick(h.clock.step(100'000'000LL));
    const player::CoreSnapshot& snap = h.core->snapshot();
    REQUIRE(snap.state == player::CoreState::Failed);
    CHECK(snap.error.find("buffering timed out") != std::string::npos);
    CHECK(snap.error.find("refilled") != std::string::npos);
    CHECK(snap.holdReason == player::HoldReason::None);
    CHECK(h.adapter.plays == 0);
}

TEST_CASE("hold: the refill deadline is anchored to the episode and fires at >= 20 s") {
    const auto probe = [](int64_t offsetNs) {
        HoldHarness h;
        startPlayingWithCushion(h);
        enterRefilling(h);
        const int64_t episodeStartNs = h.core->snapshot().holdSinceNs;
        REQUIRE(episodeStartNs > 0);
        h.core->tick(episodeStartNs + offsetNs);
        return h.core->snapshot();
    };
    SUBCASE("19.999 s is not yet the deadline") {
        const player::CoreSnapshot snap = probe(19'999'000'000LL);
        CHECK(snap.state == player::CoreState::Playing);
        CHECK(snap.holdReason == player::HoldReason::Refilling);
        CHECK(snap.terminalReason == player::TerminalReason::None);
    }
    SUBCASE("20.000 s ends at the boundary") {
        const player::CoreSnapshot snap = probe(20'000'000'000LL);
        CHECK(snap.state == player::CoreState::Failed);
        CHECK(snap.holdReason == player::HoldReason::None);
        CHECK(snap.terminalReason == player::TerminalReason::RefillTimeout);
        CHECK(snap.error.find("buffering timed out") != std::string::npos);
    }
    SUBCASE("20.001 s also ends with the typed reason") {
        const player::CoreSnapshot snap = probe(20'001'000'000LL);
        CHECK(snap.state == player::CoreState::Failed);
        CHECK(snap.terminalReason == player::TerminalReason::RefillTimeout);
    }
}

TEST_CASE("hold: renewal at 19.9 s with no advancing playback still times out") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);
    const int64_t episodeStartNs = h.core->snapshot().holdSinceNs;
    REQUIRE(episodeStartNs > 0);

    // A renewal completes late in the episode: fresh PLAYING evidence, ready
    // callbacks and trickle/queued bytes arrive, but no presentation crosses
    // the resume watermark.
    h.adapter.st.playingObserved = true;
    ++h.adapter.st.playingCallbacks;
    ++h.adapter.st.frameReady;
    for (int i = 0; i < 3; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.core->tick(episodeStartNs + 19'900'000'000LL);
    CHECK(h.core->snapshot().state == player::CoreState::Playing);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // The anchored deadline still wins at exactly 20.000 s, even if the late
    // data had admitted a resume Play.
    h.core->tick(episodeStartNs + 20'000'000'000LL);
    const player::CoreSnapshot& snap = h.core->snapshot();
    CHECK(snap.state == player::CoreState::Failed);
    CHECK(snap.terminalReason == player::TerminalReason::RefillTimeout);
    CHECK(snap.holdReason == player::HoldReason::None);
}

TEST_CASE("hold: stale frames and missing current PLAYING never finish a refill") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);
    const int64_t episodeStartNs = h.core->snapshot().holdSinceNs;
    const int64_t watermark = h.core->snapshot().presentationNs;
    const uint64_t segment = h.core->snapshot().segment;
    REQUIRE(episodeStartNs > 0);

    // Freeze automatic frame publication so the test scripts each sample.
    h.adapter.publishFrames = false;
    h.adapter.inlinePlayingOnPlay = false;
    for (int i = 0; i < 12; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    h.core->tick(episodeStartNs + 1'000'000'000LL);
    REQUIRE(h.adapter.plays == 1); // resume Play was admitted
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // An advancing PTS without a fresh current PLAYING callback is not recovery.
    h.adapter.st.hasPresentationPts = true;
    h.adapter.st.presentationPtsNs = watermark + 1'000'000'000LL;
    h.core->tick(episodeStartNs + 2'000'000'000LL);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // A fresh PLAYING and a stale-generation advancing sample are not recovery.
    h.adapter.observePlaying();
    h.adapter.st.generation = segment == 0 ? 1 : segment - 1;
    h.core->tick(episodeStartNs + 3'000'000'000LL);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // Current generation with a sample that does not cross the watermark is not.
    h.adapter.st.generation = segment;
    h.adapter.st.presentationPtsNs = watermark;
    h.core->tick(episodeStartNs + 4'000'000'000LL);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // Crossing the watermark on the current generation with current PLAYING
    // evidence finishes the episode before the deadline.
    h.adapter.st.presentationPtsNs = watermark + 1'000'000'000LL;
    h.core->tick(episodeStartNs + 5'000'000'000LL);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);
    CHECK(h.core->snapshot().state == player::CoreState::Playing);
}

TEST_CASE("hold: an expired grant during refill ends sooner with its own reason") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);
    const int64_t episodeStartNs = h.core->snapshot().holdSinceNs;
    h.io.publishFailed("HTTP 403 link expired");
    h.core->tick(episodeStartNs + 500'000'000LL);
    const player::CoreSnapshot& snap = h.core->snapshot();
    CHECK(snap.state == player::CoreState::Failed);
    CHECK(snap.error.find("media I/O failed") != std::string::npos);
    CHECK(snap.error.find("expired") != std::string::npos);
    // Not the refill deadline: the attempt's own source failure is its reason.
    CHECK(snap.terminalReason == player::TerminalReason::None);
    CHECK(snap.holdReason == player::HoldReason::None);
}

TEST_CASE("hold: a user pause during refilling stays paused and never auto-resumes") {
    HoldHarness h;
    startPlayingWithCushion(h);
    enterRefilling(h);
    REQUIRE(h.adapter.pauses == 1);

    std::string error;
    REQUIRE(h.core->pause(error));
    CHECK(h.core->snapshot().state == player::CoreState::Paused);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);
    // The firmware was already paused by the hold: the user pause does not
    // issue a second firmware pause.
    CHECK(h.adapter.pauses == 1);

    for (int i = 0; i < 12; ++i)
        h.io.pushVideo(0, 2'000'000'000LL + i * 40'000'000LL, kHoldPacketBytes);
    for (int i = 0; i < 20; ++i) h.tick();
    CHECK(h.core->snapshot().state == player::CoreState::Paused);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);
    CHECK(h.adapter.plays == 0);
    CHECK(h.adapter.pauses == 1);
}

TEST_CASE("hold: evidence publishes null unknowns and bufferedSeconds only with a parsed bitrate") {
    player::CoreSnapshot snap;
    snap.holdReason = player::HoldReason::Refilling;
    snap.holdSinceNs = 100'000'000;
    snap.holdCount = 2;
    snap.underruns = 1;
    snap.bufferedVideoBytes = 11'400'000;
    snap.bufferedAudioBytes = 200'000;
    const platform::PlaybackHoldDiagnostics hold =
        platform::playbackHoldFromCore(snap, 3'600'000'000LL);
    platform::EvidenceDiagnostics diag;
    diag.hold = hold;
    const nlohmann::json j = nlohmann::json::parse(platform::playbackEvidenceJson(
        media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{}, diag));
    CHECK(j["hold"]["reason"] == "refilling");
    CHECK(j["hold"]["sinceMs"] == 3500);
    CHECK(j["hold"]["count"] == 2);
    CHECK(j["hold"]["underruns"] == 1);
    CHECK(j["hold"]["bufferedBytes"]["video"] == 11'400'000);
    CHECK(j["hold"]["bufferedBytes"]["audio"] == 200'000);
    CHECK(j["hold"]["bufferedSeconds"].is_null()); // no parsed container bitrate

    // With a parsed container bitrate the queued seconds are computable; no
    // percentage is ever published.
    platform::PlaybackHoldDiagnostics withRate = hold;
    withRate.videoBitrateBitsPerSecond = 90'900'000.0;
    diag.hold = withRate;
    const nlohmann::json rated = nlohmann::json::parse(platform::playbackEvidenceJson(
        media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{}, diag));
    CHECK(rated["hold"]["bufferedSeconds"].get<double>() ==
          doctest::Approx(11'400'000.0 / (90'900'000.0 / 8.0)));
    CHECK_FALSE(rated.contains("percentage"));

    // Nothing observed: every hold field is null, never a plausible default.
    const nlohmann::json none = nlohmann::json::parse(platform::playbackEvidenceJson(
        media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{},
        platform::EvidenceDiagnostics{}));
    CHECK(none["hold"]["reason"].is_null());
    CHECK(none["hold"]["sinceMs"].is_null());
    CHECK(none["hold"]["count"].is_null());
    CHECK(none["hold"]["bufferedBytes"]["video"].is_null());
    CHECK(none["hold"]["bufferedBytes"]["audio"].is_null());
    CHECK(none["hold"]["bufferedSeconds"].is_null());
    CHECK(none["hold"]["underruns"].is_null());
}

TEST_CASE("PlayerHud: buffering notice is informational, never focusable, and shows while held") {
    ui::PlayerHudModel model;
    model.title = "Movie";
    model.positionNs = 60'000'000'000LL;
    model.durationNs = 600'000'000'000LL;
    model.buffering = true;
    const ui::FrameTime start{};
    ui::PlayerHud hud(model, start);
    const ui::Element& notice = hud.bufferingNotice();
    const ui::Element* label = ui::findElement(notice, "player-hud-buffering");
    REQUIRE(label != nullptr);
    CHECK(label->text == "Buffering\xe2\x80\xa6");
    CHECK_FALSE(label->focusable);
    CHECK(label->visible);
    // The notice sits in the top band, clear of the bottom HUD panel.
    CHECK(label->rect.y < 200);

    // Hiding the chrome never hides the hold notice.
    hud.handleKey(ui::RemoteKey::Back, start);
    CHECK_FALSE(hud.visible());
    CHECK(ui::findElement(hud.bufferingNotice(), "player-hud-buffering")->visible);

    // It disappears only when the model stops holding playback.
    ui::HudPlaybackState state;
    state.title = "Movie";
    state.positionNs = 60'000'000'000LL;
    state.durationNs = 600'000'000'000LL;
    state.buffering = false;
    hud.updatePlayback(state, start);
    CHECK_FALSE(ui::findElement(hud.bufferingNotice(), "player-hud-buffering")->visible);
    CHECK(hud.focusedId() != "player-hud-buffering");
}

// The packet queue never fills on a real attempt, because feeding is gated by
// what the pipeline accepts. The cushion that actually runs out is the
// firmware's own lead (last fed PTS minus presented PTS). This is the signal a
// starving 2160p remux shows: lead 0.0-0.4 s with 4-12 dropped frames/s.
TEST_CASE("hold: a collapsing firmware lead enters refilling and recovers on a restored lead") {
    HoldHarness h;
    // A stream with no end: an ingested end retires the refill goal by design.
    scriptPackets(h.io, 400);
    startPlayingWithCushion(h);
    REQUIRE(h.core->snapshot().holdReason == player::HoldReason::None);
    REQUIRE(h.adapter.pauses == 0);
    // Feed no longer publishes the presentation: the lead is scripted exactly.
    h.adapter.publishFrames = false;

    // Healthy lead: 2 s of data delivered ahead of the picture.
    h.adapter.st.hasLastFedVideoPts = true;
    h.adapter.st.lastFedVideoPtsNs = 10'000'000'000LL;
    h.adapter.st.hasPresentationPts = true;
    h.adapter.st.presentationPtsNs = 8'000'000'000LL;
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);

    // The lead collapses to 200 ms: the decoder is about to run dry.
    h.adapter.st.lastFedVideoPtsNs = 8'200'000'000LL;
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);
    CHECK(h.core->snapshot().underruns == 1);
    CHECK(h.adapter.pauses == 1);

    // A hold is not cleared by Play admission: without fresh lead it stays.
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);

    // Restored lead (1.6 s) is real renewed data, so the hold clears and the
    // transport is reopened exactly once.
    h.adapter.st.lastFedVideoPtsNs = 9'800'000'000LL;
    h.tick(); // one Play is issued; the hold waits for observed progress
    CHECK(h.adapter.plays == 1);
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);
    // Observed progress after the resume is what actually clears it: a
    // current-generation presentation crossing the resume watermark.
    h.adapter.publishFrames = false;
    h.adapter.st.hasPresentationPts = true;
    h.adapter.st.presentationPtsNs = 9'000'000'000LL;
    ++h.adapter.st.frameReady;
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);
}

TEST_CASE("hold: a lead that was never healthy does not pause a healthy start") {
    HoldHarness h;
    scriptPackets(h.io, 400);
    std::string error;
    REQUIRE(h.core->start({}, error)); // initial fill, no cushion yet
    h.adapter.refuseAfterAccepted = 1;
    for (int i = 0; i < 4; ++i) h.io.pushVideo(0, i * 40'000'000LL, kHoldPacketBytes);
    // Lead starts at zero on every attempt; that alone must not be read as
    // starvation, or every film would pause before its first picture.
    h.adapter.st.hasLastFedVideoPts = true;
    h.adapter.st.lastFedVideoPtsNs = 100'000'000LL;
    h.adapter.st.hasPresentationPts = true;
    h.adapter.st.presentationPtsNs = 0;
    for (int i = 0; i < 6; ++i) h.tick();
    CHECK(h.adapter.pauses == 0);
    CHECK(h.core->snapshot().underruns == 0);
}

// A source that is slow from the first second never reaches a 1.5 s lead, yet it
// starves exactly the same way. Measured on a throttled 4K source: lead 0.4 s,
// frames dropped, and no hold ever fired because the cushion had never been
// "established". A lead that once reached a modest mark is enough.
TEST_CASE("hold: a source that is slow from the start still holds when it collapses") {
    HoldHarness h;
    scriptPackets(h.io, 400);
    startPlayingWithCushion(h);
    h.adapter.publishFrames = false;

    // A modest lead: below the healthy mark (1.5 s), above the starvation mark.
    h.adapter.st.hasLastFedVideoPts = true;
    h.adapter.st.lastFedVideoPtsNs = 8'800'000'000LL;
    h.adapter.st.hasPresentationPts = true;
    h.adapter.st.presentationPtsNs = 8'000'000'000LL; // 800 ms
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::None);

    // Now it collapses: this is starvation even though it was never healthy.
    h.adapter.st.lastFedVideoPtsNs = 8'200'000'000LL; // 200 ms
    h.tick();
    CHECK(h.core->snapshot().holdReason == player::HoldReason::Refilling);
    CHECK(h.adapter.pauses == 1);
}
