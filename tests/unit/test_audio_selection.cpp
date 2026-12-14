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

// The pipeline half of an audio switch: it records the in-place codec changes
// and every audio packet it accepted, so a switch can only be concluded from
// facts the core can observe too. It publishes nothing on its own.
struct SwitchAdapter final : player::PipelineAdapter {
    int loads = 0, flushes = 0, arms = 0, unloads = 0;
    // Number of codec changes the firmware accepts (< 0 = all of them), so a
    // rollback can be scripted to fail after the switch was admitted.
    int codecChangesAllowed = -1;
    std::vector<std::string> codecChanges;
    std::vector<int> acceptedAudioStreams;
    std::vector<int64_t> acceptedAudioPts;
    player::LoadSpec lastSpec;
    player::PipelineStats st;
    uint64_t requests = 0;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        (void)error;
        ++loads;
        lastSpec = spec;
        st.loaded = true;
        st.playAccepted = true;
        st.playing = true;
        st.playingObserved = true;
        ++st.playingCallbacks;
        st.loadCompleted++;
        st.generation = 1;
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
        (void)error;
        ++unloads;
        st.loaded = false;
        return true;
    }

    // A flush is a new pipeline generation for the re-read segment.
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
    bool pause() override { return true; }
    // Reserved and never settled: these attempts stay playing.
    bool pushEos() override {
        st.eosRequested = ++requests;
        st.eosPending = st.eosRequested;
        return true;
    }
    void armSeek() override { ++arms; }

    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override {
        (void)optInfoJson;
        if (codecChangesAllowed == 0) return false;
        if (codecChangesAllowed > 0) --codecChangesAllowed;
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
    // position to reprime at and a track that is really decoding.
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
        // presentation a switch reprimes at.
        for (int i = 0; i < 50 && !session->snapshot().positionVerified; ++i) {
            session->tick(nowNs);
            nowNs += 1000000;
        }
        return session->snapshot().positionVerified;
    }

    // The producer hands off target audio for the attempt as it is now: the key
    // carries the revision and segment the switch posted.
    void pushAudioForCurrentAttempt(int streamIndex, int64_t ptsNs) {
        io.pushAudio(streamIndex, ptsNs);
    }

    const media::SessionSnapshot& snap() const { return session->snapshot(); }
    const player::AudioSelectionResult& sel() const { return session->audioSelection(); }

    // More old-route audio than one scheduler wake can feed (16 attempts), so
    // part of the playing track's media is still queued when a switch is
    // requested: the lead's reproduction, where the next tick met the route
    // invariant.
    void queueOldRouteAudio(int count = 21) {
        const int64_t at = snap().positionNs;
        for (int i = 0; i < count; ++i) io.pushAudio(1, at + (i + 1) * 20000000LL);
        session->tick(step());
    }
};

} // namespace

TEST_CASE("unsupported selection leaves the active audio unchanged") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    const int seeksBefore = f.io.seeks;

    // TrueHD has no Starfish route: the candidate is refused, never substituted
    // and never converted.
    CHECK_FALSE(f.session->selectAudio(3));
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().requestedIndex == 3);
    CHECK(f.sel().reason.find("truehd") != std::string::npos);
    // Nothing was asked of the producer or the pipeline: no revision, no
    // reprime, no codec change.
    CHECK(f.io.selects == 0);
    CHECK(f.io.seeks == seeksBefore);
    CHECK(f.pipe->codecChanges.empty());
    CHECK(f.snap().audioStream == 1);

    // The track that was playing keeps playing.
    f.pushAudioForCurrentAttempt(1, at + 400000000LL);
    f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
}

TEST_CASE("select acknowledgement without accepted target packets stays pending") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;

    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().requestedIndex == 2);
    CHECK(f.sel().activeIndex == 1); // the request is not the active track
    CHECK(f.snap().audioStream == 1);
    // One in-place codec change and one selection: the reprime waits until the
    // producer applied the selection, because a second identity-advancing
    // command would supersede the first.
    REQUIRE(f.pipe->codecChanges.size() == 1);
    CHECK(f.pipe->codecChanges.back() == "AAC");
    CHECK(f.io.selects == 1);
    CHECK(f.io.seeks == 0);

    // The producer acknowledges the selection; that alone proves nothing. It
    // does post the reprime, which returns to the verified position.
    f.io.completeSelect();
    f.session->tick(f.step());
    CHECK(f.io.seeks == 1);
    REQUIRE(f.io.seekTargetNs.has_value());
    CHECK(*f.io.seekTargetNs == at);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);

    // Target audio the pipeline accepts at the reprime point is the missing
    // half, and it commits the switch.
    f.pushAudioForCurrentAttempt(2, at + 20000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.sel().reason.empty());
    CHECK(f.snap().audioStream == 2);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
}

TEST_CASE("old revision packets cannot complete the switch") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    // The attempt's identity before the switch: segment 1, track revision 0.
    const player::AttemptKey before = f.io.lastKey;

    REQUIRE(f.session->selectAudio(2));
    f.io.completeSelect();
    f.session->tick(f.step()); // the selection completed: the reprime is posted
    CHECK(f.io.seeks == 1);
    const uint64_t staleBefore = f.snap().stale;

    // Target audio that belongs to the revision the switch superseded: media of
    // the old read position, at the reprime point, which would otherwise look
    // exactly like the proof.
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

    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.snap().stale > staleBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
}

TEST_CASE("target packets far ahead cannot prove a switch") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    REQUIRE(f.session->selectAudio(2));
    f.io.completeSelect();
    f.session->tick(f.step()); // the reprime is posted against the applied selection

    // Target audio the pipeline really accepted, but far beyond the reprime
    // point: it says nothing about the target track having data where the
    // viewer is watching.
    f.pushAudioForCurrentAttempt(2, at + 1200000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 2);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
}

TEST_CASE("failed reprime restores previous audio") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;

    // The target codec is accepted but the producer refuses the reprime: the
    // route can then only be rolled back.
    f.io.refuseNextSeek = true;
    REQUIRE(f.session->selectAudio(2));
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    f.io.completeSelect();
    f.session->tick(f.step()); // the reprime is refused -> rollback
    CHECK(f.sel().state == player::AudioSelectionState::Restoring);
    // The rollback re-selects the ORIGINAL index with a new revision instead of
    // assuming the previous selection is still live.
    CHECK(f.io.selects == 2);
    REQUIRE(f.pipe->codecChanges.size() == 2);
    CHECK(f.pipe->codecChanges.front() == "AAC");
    CHECK(f.pipe->codecChanges.back() == "AC3 PLUS");

    // The rollback proves itself the same way: its selection completes, its own
    // reprime is posted, and its audio is accepted near the reprime point.
    f.io.completeSelect();
    f.session->tick(f.step());
    f.pushAudioForCurrentAttempt(1, at + 20000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("reprime") != std::string::npos);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
}

TEST_CASE("failed restore exposes a playback error") {
    SwitchFixture f;
    REQUIRE(f.play());
    // The target codec change is accepted, the rollback is refused: no working
    // audio route can be named, so this is a playback error and never a switch.
    f.io.refuseNextSeek = true;
    f.pipe->codecChangesAllowed = 1;
    REQUIRE(f.session->selectAudio(2));
    f.io.completeSelect();
    f.session->tick(f.step()); // the reprime is refused, and so is the rollback
    CHECK(f.sel().state == player::AudioSelectionState::Failed);
    CHECK(f.sel().reason.find("could not be restored") != std::string::npos);
    CHECK(f.snap().error.find("could not be restored") != std::string::npos);
    f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Terminal);
    CHECK(f.snap().outcome == media::SessionOutcome::Failed);
}

TEST_CASE("switching audio with a full old-route queue cannot fail the session") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    f.queueOldRouteAudio();
    REQUIRE(f.io.packetCount() == 0); // every scripted packet left the handoff
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();
    REQUIRE(acceptedBefore < 21); // the rest is still queued: the reproduction

    REQUIRE(f.session->selectAudio(2));
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());

    // The queued media of the superseded track is dropped as stale, never
    // submitted to the new route: the session keeps playing and no old-track
    // packet reaches the pipeline.
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CAPTURE(f.snap().error);
    CHECK(f.snap().error.empty());
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.snap().audioStream == 1);

    // The switch still proves itself from target audio at the reprime point.
    f.io.completeSelect();
    f.session->tick(f.step());
    f.pushAudioForCurrentAttempt(2, at + 20000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Applied);
    CHECK(f.sel().activeIndex == 2);
    CHECK(f.snap().audioStream == 2);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
}

TEST_CASE("frozen admission during the switch keeps the old route playing") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    f.queueOldRouteAudio();
    const size_t acceptedBefore = f.pipe->acceptedAudioStreams.size();
    const uint64_t fedVideoBefore = f.snap().fedVideo;

    // The producer never acknowledges the selection: the transaction stays
    // pending while the picture keeps being fed.
    REQUIRE(f.session->selectAudio(2));
    for (int i = 0; i < 5; ++i) {
        f.io.pushVideo(0, at + 400000000LL + i * 100000000LL);
        f.io.pushAudio(1, at + 400000000LL + i * 60000000LL);
        f.session->tick(f.step());
    }

    CAPTURE(f.snap().error);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().error.empty());
    // The picture is untouched by an audio switch, and the old track's
    // admission is frozen: nothing more of it is submitted while the switch
    // is pending, and the active route is still the track that is playing.
    CHECK(f.snap().fedVideo > fedVideoBefore);
    CHECK(f.pipe->acceptedAudioStreams.size() == acceptedBefore);
    CHECK(f.sel().state == player::AudioSelectionState::Pending);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.snap().audioStream == 1);
}

TEST_CASE("rollback with queued old-route packets preserves playback") {
    SwitchFixture f;
    REQUIRE(f.play());
    const int64_t at = f.snap().positionNs;
    f.queueOldRouteAudio();
    REQUIRE(f.io.packetCount() == 0);

    REQUIRE(f.session->selectAudio(2));
    // No target evidence ever arrives: the active-playback budget expires and
    // the switch rolls back to the track that was playing.
    for (int i = 0; i < 120; ++i) f.session->tick(f.step(100000000));
    CAPTURE(f.snap().error);
    REQUIRE(f.sel().state == player::AudioSelectionState::Restoring);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().error.empty());
    CHECK(f.io.selects == 2);
    REQUIRE(f.pipe->codecChanges.size() == 2);
    CHECK(f.pipe->codecChanges.back() == "AC3 PLUS");

    // Old-route media queued while the rollback proves itself belongs to the
    // restored route: it is admitted against that route, never the one that
    // was given up on.
    for (int i = 0; i < 21; ++i) f.io.pushAudio(1, at + 500000000LL + i * 20000000LL);
    f.session->tick(f.step());
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    CHECK(f.snap().error.empty());

    f.io.completeSelect(); // the rollback's own selection is applied
    f.session->tick(f.step());
    f.pushAudioForCurrentAttempt(1, at + 20000000LL);
    for (int i = 0; i < 3; ++i) f.session->tick(f.step());
    CHECK(f.sel().state == player::AudioSelectionState::Refused);
    CHECK(f.sel().activeIndex == 1);
    CHECK(f.sel().reason.find("no accepted target audio") != std::string::npos);
    CHECK(f.snap().audioStream == 1);
    CHECK(f.snap().phase == media::SessionPhase::Playing);
    REQUIRE_FALSE(f.pipe->acceptedAudioStreams.empty());
    CHECK(f.pipe->acceptedAudioStreams.back() == 1);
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
