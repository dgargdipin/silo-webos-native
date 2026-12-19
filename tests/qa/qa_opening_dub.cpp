#include <doctest.h>

#include <chrono>
#include <optional>
#include <thread>

#include "player/media_io_worker.hpp"

/// Pause on the opening picture, then choose French after the download
/// has buffered several seconds. The replacement decoder needs the same
/// opening keyframe even though its requested position is exactly zero.
TEST_CASE("QA switching dubs at zero replays the opening keyframe") {
    using namespace std::chrono;
    using player::StreamKind;
    player::MediaIoWorker worker;
    const player::AttemptKey initial{1, 1, 0}, switched{1, 1, 1};
    REQUIRE(worker.open(initial, SILO_FIXTURE_DIR "/long-mixed.mkv"));
    const auto waitFor = [](auto ready) {
        const auto limit = steady_clock::now() + 4s;
        do {
            if (ready()) return true;
            std::this_thread::sleep_for(1ms);
        } while (steady_clock::now() < limit);
        return false;
    };
    std::optional<player::IoEvent> event;
    REQUIRE(waitFor([&] { return (event = worker.pollControl()).has_value(); }));
    REQUIRE_MESSAGE(event->kind == player::IoEvent::Kind::Opened, event->error);
    REQUIRE(event->inventory);
    player::IoSelection tracks;
    int french = -1;
    for (const auto& stream : event->inventory->streams) {
        if (stream.kind == StreamKind::Video) tracks.video = stream.index;
        if (stream.kind != StreamKind::Audio) continue;
        if (stream.language == "eng") tracks.audio = stream.index;
        if (stream.language == "fra") french = stream.index;
    }
    REQUIRE(tracks.video >= 0);
    REQUIRE(tracks.audio >= 0);
    REQUIRE(french >= 0);
    REQUIRE(worker.prepare(initial, tracks));
    // Every selected video packet in this H.264 fixture is converted.
    // Wait for the default audio lane to fill before advancing the revision.
    REQUIRE(waitFor([&] {
        const auto stats = worker.stats();
        return stats.packetsPushed >= stats.packetsConverted + player::QueueLimits{}.maxPackets;
    }));
    const auto opening = worker.pollPacket(StreamKind::Video);
    REQUIRE(opening);
    REQUIRE(opening->packet.keyFrame);
    REQUIRE(opening->packet.hasPts);
    REQUIRE(opening->packet.ptsNs == 0);
    // PlaybackCore::loadAudioRoute posts Select then Prepare on the same
    // segment with an advanced track revision and the captured position.
    tracks.startNs = opening->packet.ptsNs;
    tracks.audio = french;
    REQUIRE(worker.select(switched, tracks));
    REQUIRE(worker.prepare(switched, tracks));
    REQUIRE(waitFor([&] {
        while ((event = worker.pollControl())) {
            REQUIRE_MESSAGE(event->kind != player::IoEvent::Kind::Failed, event->error);
            if (event->key == switched && event->kind == player::IoEvent::Kind::Prepared)
                return true;
        }
        return false;
    }));
    REQUIRE(event->selection.audio == french);
    std::optional<player::IoPacket> next;
    REQUIRE(waitFor([&] { return (next = worker.pollPacket(StreamKind::Video)).has_value(); }));
    REQUIRE(next->key == switched);
    REQUIRE(next->packet.hasPts);
    CAPTURE(tracks.startNs);
    CAPTURE(event->selection.audio);
    CAPTURE(next->packet.ptsNs);
    CHECK(next->packet.keyFrame);
    CHECK(next->packet.ptsNs == opening->packet.ptsNs);
}
