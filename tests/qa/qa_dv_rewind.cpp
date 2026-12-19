#include <doctest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>

#include "player/media_io_worker.hpp"

namespace {
// The MP4 uses four-byte NAL lengths. Take the actual RPU from the
// unconverted picture so the production converter is not its own oracle.
std::string firstRpu(const std::string& sample) {
    for (size_t i = 0; i + 4 <= sample.size();) {
        uint32_t length = 0;
        for (int n = 0; n < 4; ++n)
            length = (length << 8) | static_cast<uint8_t>(sample[i++]);
        REQUIRE(length >= 2);
        REQUIRE(length <= sample.size() - i);
        if (((sample[i] >> 1) & 63) == 62) return sample.substr(i, length);
        i += length;
    }
    return {};
}
} // namespace

/// Rewind a Dolby Vision 8.1 MP4 to the beginning. Resetting the HEVC
/// converter must keep the original picture's dynamic metadata intact.
TEST_CASE("QA Dolby Vision rewind keeps the complete first RPU") {
    using namespace std::chrono;
    using player::StreamKind;
    const char* path = SILO_FIXTURE_DIR "/dv-p81.mp4";
    player::Demuxer reference;
    std::string error;
    REQUIRE_MESSAGE(reference.open(path, error), error);
    player::Packet first;
    while (reference.readNext(first) && first.kind != StreamKind::Video) {}
    REQUIRE(first.kind == StreamKind::Video);
    REQUIRE(first.data);
    REQUIRE(first.hasPts);
    const auto rpu = firstRpu(*first.data);
    REQUIRE_FALSE(rpu.empty());

    player::MediaIoWorker worker;
    const player::AttemptKey start{1, 1}, rewind{1, 2};
    REQUIRE(worker.open(start, path));
    const auto limit = steady_clock::now() + seconds(5);
    std::optional<player::IoEvent> opened;
    while (!(opened = worker.pollControl()) && steady_clock::now() < limit)
        std::this_thread::sleep_for(milliseconds(1));
    REQUIRE(opened);
    REQUIRE_MESSAGE(opened->kind == player::IoEvent::Kind::Opened, opened->error);
    REQUIRE(opened->inventory);
    player::IoSelection selection;
    selection.video = first.streamIndex;
    const auto& video = opened->inventory->streams.at(selection.video);
    REQUIRE(video.hasDovi);
    REQUIRE(video.dovi.profile == 8);
    REQUIRE(video.dovi.rpuPresent);
    REQUIRE(worker.prepare(start, selection));
    const auto picture = [&](player::AttemptKey key) {
        while (steady_clock::now() < limit) {
            while (auto event = worker.pollControl())
                REQUIRE_MESSAGE(event->kind != player::IoEvent::Kind::Failed, event->error);
            if (auto videoPacket = worker.pollPacket(StreamKind::Video)) {
                if (videoPacket->key == key) return videoPacket->packet;
                continue;
            }
            std::this_thread::sleep_for(milliseconds(1));
        }
        FAIL("timed out waiting for a video packet");
        return player::Packet{};
    };
    const auto checkOpening = [&](const player::Packet& packet) {
        REQUIRE(packet.data);
        REQUIRE(packet.hasPts);
        REQUIRE(packet.ptsNs == first.ptsNs);
        CAPTURE(rpu.size());
        CHECK(packet.data->find(std::string("\x00\x00\x01", 3) + rpu) != std::string::npos);
    };
    checkOpening(picture(start));
    for (int i = 0; i < 30; ++i) picture(start);
    REQUIRE(worker.seek(rewind, 0));
    checkOpening(picture(rewind));
}
