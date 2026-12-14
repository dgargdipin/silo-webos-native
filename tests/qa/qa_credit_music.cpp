#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Let the closing music play for nine seconds after the last picture.
/// The AAC tail exceeds a full audio queue plus the normal feed horizon.
TEST_CASE("QA closing music longer than the audio queue reaches natural end") {
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/spike-long-aac.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = 11'000'000'000;
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1, .inlineEndOfStreams = 1,
        .playingBeforePlayReturns = true, .framePerAcceptedVideo = true});
    player::PlaybackCore core(io, {1, 1}, inventory, pipe, {.clockNs = [&] { return clock.nowNs(); }});
    REQUIRE_MESSAGE(core.start({}, error), error);
    REQUIRE(io.selection.has_value());
    REQUIRE(core.route().audio.wireCodec == "AAC");

    // Keep the fixture's real AAC timing and end the picture at two seconds.
    // As in IoHandoff::pollControl, EOF waits for all packets to be collected.
    player::Packet packet;
    int video = 0, audio = 0;
    bool finished = false, eof = false;
    for (int i = 0; i < 1500; ++i) {
        while (!finished && io.packetCount() < 32) {
            if (!movie.readNext(packet) || packet.ptsNs >= inventory->durationNs) {
                finished = true;
                break;
            }
            if (packet.streamIndex == io.selection->video && packet.ptsNs < 2'000'000'000)
                ++video;
            else if (packet.streamIndex == io.selection->audio)
                ++audio;
            else
                continue;
            io.pushPacket(packet, io.lastKey);
        }
        if (finished && !eof && io.packetCount() == 0) {
            io.publishEndOfInput(io.lastSequence());
            eof = true;
        }
        core.tick(clock.advance(20'000'000));
        if (core.snapshot().state == player::CoreState::Failed ||
            core.snapshot().state == player::CoreState::Done) break;
    }
    const auto& result = core.snapshot();
    REQUIRE(video > 0);
    REQUIRE(result.fedVideo == video);
    REQUIRE(audio > 256);
    CAPTURE(result.fedAudio);
    CAPTURE(audio);
    CAPTURE(io.packetCount());
    CAPTURE(result.eosRequested);
    CAPTURE(result.error);
    CHECK(eof);
    CHECK(result.fedAudio == audio);
    CHECK(result.state == player::CoreState::Done);
}
