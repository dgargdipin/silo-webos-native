#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Resume near the end of a two-second GOP. The decoder accepts preroll
/// but only reports a picture once given the requested presentation time.
/// A checkpoint closer to the same keyframe is the control.
TEST_CASE("QA Resume feeds through the keyframe gap to the requested picture") {
    constexpr int64_t second = 1'000'000'000;
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    for (const int64_t target : {29 * second, 29 * second + 900'000'000}) {
        testsupport::VirtualClock clock;
        testsupport::ScriptedMediaIo io;
        io.perKindLanes = true;
        testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
                                                   .playingBeforePlayReturns = true});
        player::PlaybackCore core(io, {1, 1}, inventory, pipe,
                                  {.clockNs = [&] { return clock.nowNs(); }});
        REQUIRE_MESSAGE(core.start({.startNs = target}, error), error);
        REQUIRE(io.selection);
        REQUIRE(io.selection->startNs == target);
        REQUIRE(movie.seekToNs(io.selection->startNs));
        int64_t keyframe = -1;
        int64_t due = -1;
        player::Packet packet;
        while (movie.readNext(packet)) {
            if (packet.streamIndex == io.selection->video) {
                REQUIRE(packet.hasPts);
                if (keyframe < 0) {
                    REQUIRE(packet.keyFrame);
                    keyframe = packet.ptsNs;
                }
                if (packet.ptsNs >= target && due < 0) due = packet.ptsNs;
                if (packet.ptsNs > target + second) break;
            } else if (packet.streamIndex != io.selection->audio) {
                continue;
            }
            io.pushPacket(packet, io.lastKey);
        }
        REQUIRE(keyframe >= 0);
        REQUIRE(keyframe < target);
        REQUIRE(due >= target);
        bool delivered = false;
        for (int i = 0; i < 650 && !core.snapshot().hasLanding &&
                            core.snapshot().state != player::CoreState::Failed; ++i) {
            core.tick(clock.advance(20'000'000));
            if (!delivered && pipe.stats().lastFedVideoPtsNs >= due) {
                pipe.schedule({clock.nowNs(), 1, player::CallbackEvent::FrameReady, due});
                REQUIRE(pipe.deliverDue() == 1);
                delivered = true;
            }
        }
        CAPTURE(target);
        CAPTURE(keyframe);
        CAPTURE(due);
        CAPTURE(pipe.stats().lastFedVideoPtsNs);
        CAPTURE(core.snapshot().bufferedVideoBytes);
        CAPTURE(core.snapshot().error);
        CHECK(core.snapshot().hasLanding);
    }
}
