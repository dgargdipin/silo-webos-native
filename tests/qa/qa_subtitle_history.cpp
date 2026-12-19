#include <doctest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include "player/subtitle_service.hpp"
#include "tests/support/scripted_media_io.hpp"

namespace {
using namespace std::chrono_literals;
constexpr int64_t second = 1'000'000'000;

// The worker ends a batch on the first empty poll, then composes. A second
// empty poll establishes that the worker finished that pass.
struct Dialogue final : testsupport::ScriptedMediaIo {
    std::atomic<size_t> available{0};
    std::atomic<size_t> consumed{0};
    size_t next = 0;
    bool wasEmpty = false;
    bool selectSubtitle(player::AttemptKey, int stream) override { return stream == 2; }
    player::SubtitleIoState subtitleState() const override {
        return {.key = {1, 1, 1}, .streamIndex = 2};
    }
    std::optional<player::IoSubtitlePacket> pollSubtitlePacket() override {
        if (next == available.load()) {
            if (wasEmpty) consumed = next;
            wasEmpty = true;
            return std::nullopt;
        }
        wasEmpty = false;
        player::IoSubtitlePacket cue;
        cue.key = subtitleState().key;
        cue.packet.kind = player::StreamKind::Subtitle;
        cue.packet.streamIndex = 2;
        cue.packet.hasPts = true;
        cue.packet.ptsNs = static_cast<int64_t>(next++) * 2 * second;
        cue.packet.durationNs = second;
        cue.packet.data = std::make_shared<const std::string>("Line " + std::to_string(next));
        return cue;
    }
    bool deliver(size_t count) {
        available = count;
        const auto limit = std::chrono::steady_clock::now() + 5s;
        while (consumed != count && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(1ms);
        return consumed == count;
    }
};
} // namespace

/// Leave embedded subtitles on for a long film with dialogue every two
/// seconds. Recycling old lines must retain the next line before it is due.
TEST_CASE("QA subtitle history rollover keeps the next line of dialogue") {
    Dialogue io;
    player::SubtitleService::Config config;
    config.defaultFontPath = SILO_FIXTURE_DIR "/DejaVuSans.ttf";
    config.idleWaitNs = 1'000'000;
    player::SubtitleService service(io, config);
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = 2;
    track.codecName = "subrip";
    player::SelectionResult result;
    REQUIRE_MESSAGE(service.select({1, 1, 0}, track, result), result.error);
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (service.state().selected != track.index && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE_MESSAGE(service.state().selected == track.index, service.state().errorDetail);
    const auto limit = config.maxCues;
    const int64_t nextLine = static_cast<int64_t>(limit) * 2 * second;
    service.setClock({true, nextLine - 1'500'000'000, true});
    REQUIRE(io.deliver(limit));
    const auto before = service.state();
    const bool renderedPrevious = service.frame().visible;
    REQUIRE(before.selected == track.index);
    REQUIRE(before.cues > 0);
    REQUIRE(io.deliver(limit + 1));
    const auto after = service.state();
    REQUIRE(after.key == before.key);
    REQUIRE(after.diagnostics.packetsDecoded == limit + 1);
    REQUIRE(after.error == player::SubtitleError::None);
    CAPTURE(before.cues);
    CAPTURE(after.diagnostics.packetsDecoded);
    CAPTURE(after.clock.presentationNs);
    CAPTURE(nextLine);
    CHECK(after.cues > 0);
    CHECK(after.cues <= limit);
    // The QA target omits libass. When linked with the host renderer, also
    // check the overlay half a second into the new cue, after a fresh compose.
    if (renderedPrevious) {
        service.setClock({true, nextLine + 500'000'000, true});
        const auto until = std::chrono::steady_clock::now() + 2s;
        const auto composed = [&] {
            return service.state().diagnostics.composeAttempts > after.diagnostics.composeAttempts;
        };
        while (!composed() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(1ms);
        REQUIRE(composed());
        CAPTURE(renderedPrevious);
        CHECK(service.frame().visible);
    }
}
