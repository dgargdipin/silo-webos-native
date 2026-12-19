#include <doctest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../support/scripted_media_io.hpp"
#include "media/player_session.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

using testsupport::ScriptedMediaIo;

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

player::StreamInfo videoStream(int index) {
    player::StreamInfo s;
    s.index = index;
    s.kind = player::StreamKind::Video;
    s.codecName = "h264";
    s.width = 320;
    s.height = 180;
    s.fpsRate = 15;
    s.fpsScale = 1;
    return s;
}

player::StreamInfo audioStream(int index, const char* codec,
                               player::StreamRole role = player::StreamRole::Main) {
    player::StreamInfo s;
    s.index = index;
    s.kind = player::StreamKind::Audio;
    s.codecName = codec;
    s.channels = 2;
    s.sampleRate = 48000;
    s.role = role;
    return s;
}

// The pipeline half of an audio switch on this firmware. The in-place codec
// change is never used (the TV answers the full in-place transaction with a
// terminal STR_ERROR), so a switch is only a reload: every Load, every Unload
// and every accepted audio packet is recorded here, and the double publishes
// nothing on its own.
struct SwitchAdapter final : player::PipelineAdapter {
    int loads = 0;         // Loads the firmware accepted
    int attemptedLoads = 0; // Loads that were submitted
    int unloads = 0;
    int pauses = 0;
    int flushes = 0;
    // Loads the firmware refuses from here on (0 = accepts all): 1 refuses the
    // reload, 2 refuses the reload and its restoration.
    int failLoads = 0;
    bool unloadOk = true;
    // The in-place mechanism, kept for other firmware: this device never sees
    // the call, so recording it is how a test proves it is unused.
    std::vector<std::string> codecChanges;
    std::vector<player::LoadSpec> specs;
    std::vector<int> acceptedAudioStreams;
    std::vector<int64_t> acceptedAudioPts;
    player::PipelineStats st;
    uint64_t requests = 0;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++attemptedLoads;
        if (failLoads > 0) {
            --failLoads;
            error = "the firmware refused the load";
            return false;
        }
        ++loads;
        specs.push_back(spec);
        // A Load is a new pipeline generation: the retired pipeline's readiness
        // and presentation do not survive it.
        st.hasPresentationPts = false;
        st.presentationPtsNs = -1;
        ++st.generation;
        st.loaded = true;
        st.playAccepted = true;
        st.playing = true;
        st.playingObserved = true;
        ++st.playingCallbacks;
        st.loadCompleted++;
        return true;
    }

    player::FeedResult feed(const player::Packet& p) override {
        if (p.kind == player::StreamKind::Video) {
            ++st.fedVideoPackets;
            if (p.hasPts) {
                st.hasPresentationPts = true;
                st.presentationPtsNs = p.ptsNs;
                ++st.frameReady;
            }
            return player::FeedResult::Ok;
        }
        ++st.fedAudioPackets;
        acceptedAudioStreams.push_back(p.streamIndex);
        acceptedAudioPts.push_back(p.feedPtsNs());
        return player::FeedResult::Ok;
    }

    bool unload(int, std::string& error) override {
        if (!unloadOk) {
            error = "the firmware refused the unload";
            return false;
        }
        ++unloads;
        st.loaded = false;
        st.playAccepted = false;
        st.playing = false;
        return true;
    }

    bool flush() override {
        ++flushes;
        st.hasPresentationPts = false;
        st.presentationPtsNs = -1;
        ++st.generation;
        return true;
    }
    bool play() override {
        st.playAccepted = true;
        st.playing = true;
        ++st.playingCallbacks;
        return true;
    }
    bool pause() override {
        ++pauses;
        return true;
    }
    // Reserved and never settled: these attempts stay playing.
    bool pushEos() override {
        st.eosRequested = ++requests;
        st.eosPending = st.eosRequested;
        return true;
    }
    void armSeek() override {}
    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override {
        (void)optInfoJson;
        codecChanges.push_back(codecName);
        return true;
    }

    player::PipelineStats stats() const override { return st; }
};

media::PlaybackRequest playbackRequest() {
    media::PlaybackRequest req;
    req.source.uri = fixture("spike-clear.mkv");
    req.windowId = "wayland-window";
    return req;
}

// One played attempt whose file carries three audio tracks: the programme
// track (EAC3, index 1), a second route (AAC, index 2) and a track with no
// pipeline route at all (TrueHD, index 3).
struct SwitchFixture {
    ScriptedMediaIo io;
    std::unique_ptr<SwitchAdapter> adapter = std::make_unique<SwitchAdapter>();
    SwitchAdapter* pipe = adapter.get();
    std::unique_ptr<media::PlayerSession> session;
    int64_t nowNs = 0;

    SwitchFixture() {
        auto inventory = std::make_shared<player::OpenedMedia>();
        // TrueHD outranks EAC3 but is flagged commentary: the programme track
        // is chosen automatically, while the unsupported one stays selectable
        // by hand (and is then refused).
        inventory->streams = {videoStream(0), audioStream(1, "eac3"), audioStream(2, "aac"),
                              audioStream(3, "truehd", player::StreamRole::Commentary)};
        inventory->durationNs = 40000000000LL;
        io.inventory = inventory;
        session = std::make_unique<media::PlayerSession>(io, std::move(adapter));
    }

    int64_t step(int64_t by = 1000000) {
        nowNs += by;
        return nowNs;
    }

    bool tickTo(media::SessionPhase phase, int maxTicks = 20000) {
        for (int i = 0; i < maxTicks && session->snapshot().phase != phase; ++i) {
            session->tick(nowNs);
            nowNs += 1000000;
        }
        return session->snapshot().phase == phase;
    }

    // Opens the attempt and plays a few frames, so the switch has a verified
    // position to resume at and a track that is really decoding.
    bool play(int frames = 4) {
        std::string error;
        if (!session->open(playbackRequest(), error)) return false;
        session->tick(nowNs);
        for (int i = 0; i < frames; ++i) {
            io.pushVideo(0, i * 100000000LL);
            io.pushAudio(1, i * 100000000LL);
        }
        if (!tickTo(media::SessionPhase::Playing)) return false;
        // The transition to Playing precedes the first feed: wait for the
        // presentation a switch captures.
        for (int i = 0; i < 50 && !session->snapshot().positionVerified; ++i) {
            session->tick(nowNs);
            nowNs += 1000000;
        }
        return session->snapshot().positionVerified;
    }

    // The producer hands off a packet for the attempt as it is now: the key
    // carries the identity the reload established.
    void pushAudioForCurrentAttempt(int streamIndex, int64_t ptsNs) {
        io.pushAudio(streamIndex, ptsNs);
    }

    const media::SessionSnapshot& snap() const { return session->snapshot(); }
    const player::AudioSelectionResult& sel() const { return session->audioSelection(); }

    // More old-route audio than one scheduler wake can feed (16 attempts), so
    // part of the playing track's media is still queued when a switch is
    // requested.
    void queueOldRouteAudio(int count = 21) {
        const int64_t at = snap().positionNs;
        for (int i = 0; i < count; ++i) io.pushAudio(1, at + (i + 1) * 20000000LL);
        session->tick(step());
    }

    // The evidence the reload owes: a fresh picture and target audio at the
    // captured position, from the pipeline that was just loaded.
    void deliverEvidence(int streamIndex, int64_t at) {
        io.pushVideo(0, at);
        io.pushAudio(streamIndex, at + 20000000LL);
        for (int i = 0; i < 4 && sel().state != player::AudioSelectionState::Applied; ++i)
            session->tick(step());
    }
};

} // namespace

TEST_CASE("unsupported selection leaves the active audio unchanged") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    const int preparesBefore = f.io.prepares;

    // TrueHD has no Starfish route: the candidate is refused, never substituted
    // and never converted.
    CHECK_FALSE(f.session->selectAudio(3));
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().requestedIndex == 3);
    CHECK(f.sel().reason.find("truehd") != std::string::npos);
    // Nothing was asked of the producer or the pipeline: no identity, no
    // prepare, no Load and no teardown.
    CHECK(f.io.selects == 0);
    CHECK(f.io.prepares == preparesBefore);
    CHECK(f.pipe->attemptedLoads == 1);
    CHECK(f.pipe->unloads == 0);
    CHECK(f.pipe->codecChanges.empty());
    CHECK(f.snap().audioStream == 1);

    // The track that was playing keeps playing.
    f.pushAudioForCurrentAttempt(1, at + 400000000LL);
    f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
}

TEST_CASE("an audio change reloads the pipeline and resumes at the captured position") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(at > 0);
    const uint64_t generationBefore = f.pipe->st.generation;
    REQUIRE(f.pipe->specs.size() == 1);
    const std::string videoCodec = f.pipe->specs.front().videoCodec;

    REQUIRE(f.session->selectAudio(2));

    // The reload is this firmware's only mechanism: the in-place codec change is
    // never called, the pipeline that decoded the old route is retired and
    // proven retired, and a fresh one is loaded over it.
    CHECK(f.pipe->codecChanges.empty());
    CHECK(f.pipe->unloads == 1);
    REQUIRE(f.pipe->attemptedLoads == 2);
    CHECK(f.pipe->loads == 2);
    CHECK(f.pipe->st.generation > generationBefore);
    // The explicitly requested stream is loaded with its codec and options,
    // preserving the picture's configuration and the exported plane.
    const player::LoadSpec& reloaded = f.pipe->specs.back();
    CHECK(reloaded.audioCodec == "AAC");
    CHECK(reloaded.needAudio);
    CHECK(reloaded.videoCodec == videoCodec);
    CHECK(reloaded.windowId == "wayland-window");
    // The producer was positioned at the captured position before the Load, so
    // playback resumes there instead of restarting at zero or asking again.
    CHECK(reloaded.ptsToDecodeNs == at);
    REQUIRE(f.io.selection.has_value());
    CHECK(f.io.selection->audio == 2);
    CHECK(f.io.selection->video == 0);
    CHECK(f.io.selection->startNs == at);
    // Nothing is claimed while the evidence is owed.
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().audioStream == 1);

    f.deliverEvidence(2, at);
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.snap().audioStream == 2);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
    // The target track and first picture prove the switch applied; a frozen
    // landing does not alone make a new checkpoint eligible.
    CHECK(f.snap().hasLanding);
    CHECK(f.snap().landingTargetNs == at);
    CHECK(f.snap().landingNs >= at - 500000000LL);
    CHECK(f.snap().hasObservedPosition);
    CHECK(f.snap().observedPositionNs == f.snap().landingNs);
    CHECK_FALSE(f.snap().positionVerified);
    const auto landing = f.snap();
    constexpr int64_t nextFrame = 40000000LL;
    f.io.pushVideo(0, at + nextFrame);
    for (int i = 0; i < 4 && !f.snap().positionVerified; ++i)
        f.session->tick(f.step());
    CHECK(f.snap().positionVerified);
    CHECK(f.snap().positionNs == at + nextFrame);
    CHECK(f.snap().segment == landing.segment);
    CHECK(f.snap().landingNs == landing.landingNs);
}

TEST_CASE("a preparation acknowledgement alone does not apply a switch") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();

    // The producer acknowledges nothing at all.
    f.io.publishPrepared = false;
    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Pending);

    // The requested stream's media is offered at the captured position, but the
    // producer never acknowledged the preparation: the new segment is never fed,
    // so nothing of the target track reaches the pipeline.
    f.io.pushVideo(0, at);
    f.pushAudioForCurrentAttempt(2, at + 20000000LL);
    for (int i = 0; i < 4; ++i) f.session->tick(f.step());
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
}

TEST_CASE("target packets far ahead cannot prove a switch") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));

    // Target audio the pipeline really accepted, but far beyond the captured
    // position: it says nothing about the target track having data where the
    // viewer is watching.
    f.io.pushVideo(0, at);
    f.pushAudioForCurrentAttempt(2, at + 1200000000LL);
    for (int i = 0; i < 4; ++i) f.session->tick(f.step());
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
}

TEST_CASE("a target packet without a timestamp cannot prove a switch") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));

    // An accepted target packet carries no timestamp at all: it cannot say where
    // the target track has data, so it is never the switch's proof.
    player::Packet untimed;
    untimed.kind = player::StreamKind::Audio;
    untimed.streamIndex = 2;
    untimed.durationNs = 40000000;
    untimed.hasPts = false;
    untimed.hasDts = false;
    untimed.data = std::make_shared<const std::string>(32, '\x05');
    f.io.pushPacket(std::move(untimed), f.io.lastKey);
    f.io.pushVideo(0, at);

    for (int i = 0; i < 4; ++i) f.session->tick(f.step());
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
}

TEST_CASE("old queued audio cannot satisfy the new route") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    // The attempt's identity before the switch.
    const player::AttemptKey before = f.io.lastKey;
    f.queueOldRouteAudio();
    REQUIRE(f.io.packetCount() == 0); // every scripted packet left the handoff
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();
    REQUIRE(acceptedBefore < 21); // the rest is still queued
    const uint64_t staleBefore = f.snap().stale;

    REQUIRE(f.session->selectAudio(2));

    // Target audio that belongs to the identity the reload superseded: exactly
    // the packet at the captured position that would otherwise be the proof.
    player::Packet superseded;
    superseded.kind = player::StreamKind::Audio;
    superseded.streamIndex = 2;
    superseded.ptsNs = at;
    superseded.dtsNs = at;
    superseded.hasPts = true;
    superseded.hasDts = true;
    superseded.durationNs = 40000000;
    superseded.data = std::make_shared<const std::string>(32, '\x05');
    f.io.pushPacket(std::move(superseded), before);

    for (int i = 0; i < 4; ++i) f.session->tick(f.step());

    // The superseded identity's media is dropped as stale, the queued old-route
    // audio is never submitted, and no packet of either reached the new route:
    // the switch stays pending instead of being proven by the old read position.
    CHECK(f.snap().stale > staleBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().audioStream == 1);
    // The reload owes a landing, so the attempt reports a seek in flight: what it
    // must not report is an ended attempt.
    CHECK(f.snap().phase != media::SessionPhase::Terminal);
    CAPTURE(f.snap().error);
    CHECK(f.snap().error.empty());
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);

    // The switch still proves itself from the new identity's own evidence.
    f.deliverEvidence(2, at);
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.snap().audioStream == 2);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
}

TEST_CASE("a second request cannot overwrite the first transaction's identity") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));
    const uint64_t revision = f.sel().revision;
    REQUIRE(revision != 0);
    const int selectsBefore = f.io.selects;
    const int preparesBefore = f.io.prepares;
    const int attemptedLoadsBefore = f.pipe->attemptedLoads;

    // A second request while the first is in flight is refused, and the first
    // transaction's published identity is not rewritten by it.
    CHECK_FALSE(f.session->selectAudio(1));
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.sel().revision == revision);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("already pending") != std::string::npos); // named to the viewer
    CHECK(f.io.selects == selectsBefore);
    CHECK(f.io.prepares == preparesBefore);
    CHECK(f.pipe->attemptedLoads == attemptedLoadsBefore);

    // The first transaction is still the one that settles, under its own
    // identity.
    f.deliverEvidence(2, at);
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.sel().revision == revision);
}

TEST_CASE("a target pipeline error restores the previous route instead of ending playback") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));

    // The device's own failure: the firmware answers the target route with
    // STR_ERROR. It ends the target route, not the attempt.
    f.pipe->st.errors = 1;
    f.pipe->st.lastError = "STR_ERROR";
    f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Restoring);
    CHECK(f.snap().phase != media::SessionPhase::Terminal);
    CHECK(f.snap().error.empty());
    // One bounded restoration of the previous track, at the captured position.
    CHECK(f.io.selects == 2);
    REQUIRE(f.io.selection.has_value());
    CHECK(f.io.selection->audio == 1);
    CHECK(f.io.selection->startNs == at);

    // Clear the retired pipeline's failure: the restoration is proven by its own
    // evidence.
    f.pipe->st.errors = 0;
    f.pipe->st.lastError.clear();
    f.deliverEvidence(1, at);
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("STR_ERROR") != std::string::npos);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
}

TEST_CASE("a failed target reload restores the previous track once") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    // The target Load is refused; the restoration's Load is not.
    f.pipe->failLoads = 1;
    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Restoring);
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("load") != std::string::npos);

    // Exactly one bounded restoration: the previous track, at the captured
    // position, through a fresh pipeline.
    CHECK(f.io.selects == 2);
    CHECK(f.io.prepares == 3); // the start's, the reload's and the restoration's
    REQUIRE(f.io.selection.has_value());
    CHECK(f.io.selection->audio == 1);
    CHECK(f.io.selection->startNs == at);
    CHECK(f.pipe->unloads == 2);
    CHECK(f.pipe->attemptedLoads == 3); // refused reload, accepted restoration
    CHECK(f.pipe->loads == 2);
    CHECK(f.pipe->codecChanges.empty());

    f.deliverEvidence(1, at);
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().error.empty());

    // Restored ONCE: nothing further is posted while the attempt keeps playing.
    const int selects = f.io.selects;
    const int prepares = f.io.prepares;
    const int unloads = f.pipe->unloads;
    for (int i = 0; i < 5; ++i) {
        f.io.pushVideo(0, at + (i + 1) * 100000000LL);
        f.io.pushAudio(1, at + (i + 1) * 100000000LL);
        f.session->tick(f.step());
    }
    CHECK(f.io.selects == selects);
    CHECK(f.io.prepares == prepares);
    CHECK(f.pipe->unloads == unloads);
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
}

TEST_CASE("a failed restoration is an explicit terminal error with both reasons") {
    SwitchFixture f;
    REQUIRE(f.play());
    // The reload and its restoration are both refused: neither route can be
    // established.
    f.pipe->failLoads = 2;
    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Failed);
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.sel().activeIndex == -1); // no track is claimed
    CHECK(f.snap().audioStream == -1);
    // Both reasons are retained, never just the last one.
    CHECK(f.sel().reason.find("load") != std::string::npos);
    CHECK(f.sel().reason.find("could not be restored") != std::string::npos);
    CHECK(f.snap().error == f.sel().reason);

    f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Terminal);
    CHECK(f.snap().outcome == media::SessionOutcome::Failed);
}

TEST_CASE("a reload that cannot retire the pipeline leaves the working route untouched") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    const int preparesBefore = f.io.prepares;
    f.pipe->unloadOk = false;
    CHECK_FALSE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("retired") != std::string::npos);
    // Nothing moved: no identity, no prepare, no Load, and the committed route
    // still names the track that is decoding.
    CHECK(f.io.selects == 0);
    CHECK(f.io.prepares == preparesBefore);
    CHECK(f.pipe->attemptedLoads == 1);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);

    f.pushAudioForCurrentAttempt(1, at + 400000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
}

TEST_CASE("a paused switch keeps pause and stays pending until evidence arrives") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->pause());
    REQUIRE(f.snap().phase == media::SessionPhase::Paused);
    const int pausesBefore = f.pipe->pauses;
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();
    const uint64_t fedVideoBefore = f.snap().fedVideo;

    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    // The fresh Load starts playing: the viewer's transport is restored before
    // anything is fed.
    CHECK(f.pipe->pauses == pausesBefore + 1);
    CHECK(f.snap().phase == media::SessionPhase::Paused);

    // Evidence offered while paused is not fed, and the switch keeps its budget
    // (active playback only), so it stays pending far past that budget.
    f.io.pushVideo(0, at);
    f.pushAudioForCurrentAttempt(2, at + 20000000LL);
    for (int i = 0; i < 120; ++i) f.session->tick(f.step(100000000));
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().phase == media::SessionPhase::Paused);
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);
    CHECK(f.snap().fedVideo == fedVideoBefore);
    CHECK(f.snap().error.empty());

    // The resume is what supplies the evidence the switch owes.
    REQUIRE(f.session->play());
    for (int i = 0; i < 6 && f.sel().state != player::AudioSelectionState::Applied; ++i)
        f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.snap().audioStream == 2);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
}

TEST_CASE("a switch with a full old-route queue cannot fail the session") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    f.queueOldRouteAudio();
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();
    const uint64_t fedVideoBefore = f.snap().fedVideo;

    REQUIRE(f.session->selectAudio(2));
    // The picture keeps being fed from the pipeline the reload established, and
    // the queued media of the superseded route is dropped as stale: the session
    // keeps playing and no old-route packet reaches the new pipeline.
    for (int i = 0; i < 3; ++i) {
        f.io.pushVideo(0, at + (i + 1) * 100000000LL);
        f.session->tick(f.step());
    }

    CAPTURE(f.snap().error);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().error.empty());
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.snap().audioStream == 1);

    f.deliverEvidence(2, at);
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.snap().audioStream == 2);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().fedVideo > fedVideoBefore);
}

TEST_CASE("the switch budget expires into a proven restoration, not a claimed track") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    f.queueOldRouteAudio();

    REQUIRE(f.session->selectAudio(2));
    // No target evidence ever arrives: the active-playback budget expires and
    // the switch restores the track that was playing.
    for (int i = 0; i < 120; ++i) f.session->tick(f.step(100000000));
    CAPTURE(f.snap().error);
    REQUIRE(f.sel().state == player::AudioSelectionState::Restoring);
    // The restoration owes a landing, so the attempt reports a seek in flight:
    // what it must not report is an ended attempt.
    CHECK(f.snap().phase != media::SessionPhase::Terminal);
    CHECK(f.snap().error.empty());
    CHECK(f.io.selects == 2);
    REQUIRE(f.io.selection.has_value());
    CHECK(f.io.selection->audio == 1);
    CHECK(f.io.selection->startNs == at);
    // Nothing is named as active while the restoration is unproven.
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().audioStream == 1);

    f.deliverEvidence(1, at);
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("budget") != std::string::npos);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
}

TEST_CASE("a restoration that never proves itself is a terminal error") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));
    // The restoration is posted but never proven: no preparation
    // acknowledgement and no evidence, so the target's budget and then the
    // restoration's own budget expire.
    f.io.publishPrepared = false;
    for (int i = 0; i < 260; ++i) f.session->tick(f.step(100000000));
    CAPTURE(f.snap().error);
    REQUIRE(f.sel().state == player::AudioSelectionState::Failed);
    CHECK(f.sel().activeIndex == -1);
    CHECK(f.snap().audioStream == -1);
    CHECK(f.sel().reason.find("could not be restored") != std::string::npos);
    CHECK(f.snap().phase == media::SessionPhase::Terminal);
    CHECK(f.snap().outcome == media::SessionOutcome::Failed);
    CHECK(f.snap().error == f.sel().reason);
}

TEST_CASE("initial AudioChoiceRequired resolves without reopening") {
    ScriptedMediaIo io;
    auto inventory = std::make_shared<player::OpenedMedia>();
    // The programme track has no route, a second track does: the viewer must
    // choose, and the choice must not reopen the resource.
    inventory->streams = {videoStream(0), audioStream(1, "truehd"), audioStream(2, "eac3")};
    inventory->durationNs = 40000000000LL;
    io.inventory = inventory;
    auto adapter = std::make_unique<SwitchAdapter>();
    SwitchAdapter* pipe = adapter.get();
    media::PlayerSession session(io, std::move(adapter));
    std::string error;
    REQUIRE(session.open(playbackRequest(), error));
    session.tick(0);
    REQUIRE(session.snapshot().phase == media::SessionPhase::ChoosingAudio);
    CHECK(session.snapshot().audioStream == -1);
    CHECK(pipe->loads == 0);
    CHECK(io.opens == 1);

    REQUIRE(session.chooseAudio(2));
    CHECK(io.opens == 1); // the same media attempt
    CHECK(pipe->loads == 1);
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);
    CHECK(session.snapshot().audioStream == 2);
    CHECK(session.audioSelection().activeIndex == 2);
    CHECK(session.audioSelection().state == player::AudioSelectionState::Idle);
}
