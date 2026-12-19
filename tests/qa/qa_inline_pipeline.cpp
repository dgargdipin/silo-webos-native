#include <doctest.h>

#include <memory>
#include <mutex>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
// Single-load adapter. Use Starfish's own declaration and callback gates,
// with synchronous success for the calls that would require the TV.
struct InlinePipeline final : player::PipelineAdapter {
    player::PipelineStats evidence;
    player::EosTracker eos;
    player::SeekSetup seek;
    player::CallbackGap gap;
    std::mutex mutex;
    uint64_t seq = 0;
    bool playOk = false, playFailed = false;
    std::string pending;
    player::CallbackDispatch dispatch{{mutex, evidence, eos, seek, gap, seq,
                                       playOk, playFailed, pending}};
    std::string declaredAtLoad;
    std::string acceptedHdr;
    std::string hdrAtPlay;
    int lastAudio = -1;

    bool load(const player::LoadSpec& spec, std::string&) override {
        evidence.generation = 1;
        eos.reset(1);
        eos.setCallbackContext(1);
        declaredAtLoad = spec.hdrInfoJson;
        player::declareHdrBeforeLoad(evidence, pending, declaredAtLoad);
        const auto actions = dispatch.onEvent(1, player::CallbackEvent::LoadCompleted, 0,
                                              "LOADCOMPLETED", 0, {}, 10);
        if (!actions.wantHdr.empty()) REQUIRE(setHdrInfo(actions.wantHdr));
        if (dispatch.admitPlay(1)) {
            hdrAtPlay = acceptedHdr;
            dispatch.beginPlay(1);
            REQUIRE(dispatch.commitPlay(1, true));
            dispatch.onEvent(1, player::CallbackEvent::Playing, 0, "PLAYING", 0, {}, 11);
        }
        return true;
    }
    bool setHdrInfo(const std::string& payload) override {
        if (!dispatch.commitHdr(1, payload, true, true)) return false;
        acceptedHdr = payload;
        return true;
    }
    player::FeedResult feed(const player::Packet& packet) override {
        if (packet.kind == player::StreamKind::Audio) lastAudio = packet.streamIndex;
        if (packet.kind == player::StreamKind::Video)
            dispatch.onEvent(1, player::CallbackEvent::FrameReady, 0, "FRAMEREADY",
                             packet.ptsNs, {}, 12);
        return player::FeedResult::Ok;
    }
    bool changeAudioCodec(const std::string&, const std::string&) override { return true; }
    bool flush() override {
        ++evidence.generation;
        evidence.hasPresentationPts = false;
        return true;
    }
    player::PipelineStats stats() const override { return evidence; }
    bool unload(int, std::string&) override { return true; }
    bool play() override { return true; }
    bool pause() override { return true; }
    bool pushEos() override { return false; }
};

std::shared_ptr<player::OpenedMedia> probe(player::Demuxer& movie, const char* path) {
    std::string error;
    REQUIRE_MESSAGE(movie.open(path, error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    return inventory;
}
} // namespace

/// Start an HDR10 original on a pipeline that completes Load before it
/// returns. The first Play must already have the movie's HDR declaration.
TEST_CASE("QA inline Load completion cannot start Play ahead of HDR10") {
    player::Demuxer movie;
    const auto inventory = probe(movie, SILO_FIXTURE_DIR "/spike-hdr10.mp4");
    testsupport::ScriptedMediaIo io;
    InlinePipeline pipe;
    player::PlaybackCore core(io, {1, 1}, inventory, pipe);
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    const auto expected = player::buildHdrInfoPayload(core.route().hdr);
    REQUIRE(expected.find("HDR10") != std::string::npos);
    REQUIRE(pipe.playOk);
    REQUIRE(pipe.acceptedHdr == expected);
    CAPTURE(pipe.declaredAtLoad.size());
    CAPTURE(pipe.evidence.playCalls);
    CAPTURE(pipe.acceptedHdr.size());
    CHECK(pipe.hdrAtPlay == expected);
}

/// Switch from English to French while half a second of English AAC has
/// arrived in one burst. Old packets must not kill the new selection.
TEST_CASE("QA switching language survives queued English audio") {
    player::Demuxer movie;
    const auto inventory = probe(movie, SILO_FIXTURE_DIR "/dual-audio.mkv");
    int english = -1, french = -1;
    for (const auto& track : inventory->streams) {
        if (track.kind != player::StreamKind::Audio) continue;
        if (track.language == "eng") english = track.index;
        if (track.language == "fra") french = track.index;
    }
    REQUIRE(english >= 0);
    REQUIRE(french >= 0);
    testsupport::ScriptedMediaIo io;
    io.publishSelectCompleted = true;
    testsupport::VirtualClock clock;
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
                                               .playingBeforePlayReturns = true,
                                               .framePerAcceptedVideo = true});
    player::PlaybackCore core(io, {1, 1}, inventory, pipe,
                              {.clockNs = [&] { return clock.nowNs(); }});
    const auto tick = [&] { core.tick(clock.advance(16'000'000)); };
    std::string error;
    REQUIRE_MESSAGE(core.start({}, error), error);
    REQUIRE(io.selection.has_value());
    REQUIRE(io.selection->audio == english);
    const int video = io.selection->video;
    io.pushVideo(video, 0);
    tick();
    tick();
    REQUIRE(core.snapshot().hasVerifiedPosition);

    // 24 AAC frames at 48 kHz exceed one scheduler wake (16 submissions).
    player::Packet packet;
    int queued = 0;
    while (queued < 24 && movie.readNext(packet)) {
        if (packet.streamIndex != english) continue;
        io.pushPacket(packet, io.lastKey);
        ++queued;
    }
    REQUIRE(queued == 24);
    tick();
    REQUIRE(io.packetCount() == 0);
    const auto sent = core.snapshot().fedAudio;
    REQUIRE(sent > 0);
    REQUIRE(sent < 24);
    REQUIRE_MESSAGE(core.selectAudio(french, error), error);
    tick();
    CAPTURE(queued);
    CAPTURE(sent);
    CAPTURE(io.selection->audio);
    CAPTURE(core.snapshot().error);
    REQUIRE(core.snapshot().state != player::CoreState::Failed);
    // A switch now repositions the reader through prepare on reload.
    REQUIRE(io.prepares == 2);
    REQUIRE(io.selection->startNs == 0);
    io.pushVideo(video, io.selection->startNs);
    io.pushAudio(french, io.selection->startNs);
    for (int frame = 0; frame < 4; ++frame) tick();
    REQUIRE_FALSE(pipe.ledger().entries().empty());
    CHECK(pipe.ledger().entries().back().streamIndex == french);
    CHECK(core.audioSelection().state == player::AudioSelectionState::Applied);
    CHECK(core.audioSelection().activeIndex == french);
}
