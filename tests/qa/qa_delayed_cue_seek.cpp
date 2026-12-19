#include <doctest.h>

#include <chrono>
#include <optional>
#include <thread>

#include "player/media_io_worker.hpp"
#include "player/subtitle_controls.hpp"

/// Set subtitle delay to +5 s on long-mixed.mkv. Skip from 27 to 37 s,
/// inside the delayed 30–34 s line. The subtitle lane must still supply
/// that line, even though its packet precedes the destination keyframe.
TEST_CASE("QA a ten second skip retains the caption due after positive delay") {
    using namespace std::chrono;
    using player::StreamKind;
    constexpr int64_t second = 1'000'000'000;
    player::SubtitleControls controls;
    controls.delayMs = 5000;
    REQUIRE_FALSE(controls.normalize());
    const int64_t cueTime = 37 * second - controls.delayMs * 1'000'000LL;
    const auto read = [&](bool skip) {
        player::MediaIoWorker worker;
        const player::AttemptKey start{1, 1}, jump{1, 2};
        REQUIRE(worker.open(start, SILO_FIXTURE_DIR "/long-mixed.mkv"));
        const auto limit = steady_clock::now() + 4s;
        std::optional<player::IoEvent> event;
        while (!(event = worker.pollControl()) && steady_clock::now() < limit)
            std::this_thread::sleep_for(1ms);
        REQUIRE(event);
        REQUIRE_MESSAGE(event->kind == player::IoEvent::Kind::Opened, event->error);
        REQUIRE(event->inventory);
        const auto& streams = event->inventory->streams;
        REQUIRE(streams.at(3).kind == StreamKind::Subtitle);
        REQUIRE(worker.selectSubtitle(start, 3));
        player::IoSelection tracks;
        tracks.video = 0;
        tracks.audio = 1;
        tracks.startNs = 27 * second;
        REQUIRE(worker.prepare(start, tracks));
        bool jumped = false;
        int64_t videoPts = -1;
        int64_t due = -1;
        while (videoPts < 40 * second && steady_clock::now() < limit) {
            while (auto result = worker.pollControl())
                REQUIRE_MESSAGE(result->kind != player::IoEvent::Kind::Failed, result->error);
            while (worker.pollPacket(StreamKind::Audio)) {}
            const auto picture = worker.pollPacket(StreamKind::Video);
            if (!picture) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            if (picture->key != (jumped ? jump : start)) continue;
            videoPts = picture->packet.ptsNs;
            if (skip && !jumped && videoPts >= 27 * second) {
                REQUIRE(worker.seek(jump, 37 * second));
                jumped = true;
                continue;
            }
            if (skip && !jumped) continue;
            while (auto cue = worker.pollSubtitlePacket()) {
                if (cue->key.segment != picture->key.segment) continue;
                const auto& p = cue->packet;
                if (p.hasPts && p.ptsNs <= cueTime && cueTime < p.ptsNs + p.durationNs)
                    due = p.ptsNs;
            }
        }
        REQUIRE(videoPts >= 40 * second);
        REQUIRE(worker.subtitleState().streamIndex == 3);
        return due;
    };
    const auto continuous = read(false);
    REQUIRE(continuous >= 30 * second);
    REQUIRE(continuous < 31 * second);
    const auto afterSkip = read(true);
    CAPTURE(controls.delayMs);
    CAPTURE(cueTime);
    CHECK(afterSkip == continuous);
}
