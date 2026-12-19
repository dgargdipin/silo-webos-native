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

// Two Matroska PGS display sets. There is no BlockDuration. The second
// composition supplies the end time by replacing the first with zero objects.
struct PgsLane final : testsupport::ScriptedMediaIo {
    std::atomic<int> available{0};
    int sent = 0;
    bool selectSubtitle(player::AttemptKey, int index) override { return index == 2; }
    player::SubtitleIoState subtitleState() const override {
        return {.key = {1, 1, 1}, .streamIndex = 2};
    }
    std::optional<player::IoSubtitlePacket> pollSubtitlePacket() override {
        if (sent == available.load()) return std::nullopt;
        static constexpr unsigned char show[] = {
            // 1920x1080, epoch start, one forced object at (200, 900).
            0x16,0,19, 7,128,4,56,0x10,0,0,0x80,0,0,1, 0,0,0,0x40,0,200,3,132,
            0x17,0,10, 1,0,0,200,3,132,0,2,0,2, // window
            0x14,0,7, 0,0,1,235,128,128,255,     // opaque white
            0x15,0,19, 0,0,0,0xc0,0,0,12,0,2,0,2, 1,1,0,0,1,1,0,0,
            0x80,0,0
        };
        static constexpr unsigned char clear[] = {
            0x16,0,11, 7,128,4,56,0x10,0,1,0,0,0,0,
            0x80,0,0
        };
        player::IoSubtitlePacket out;
        out.key = subtitleState().key;
        out.packet.kind = player::StreamKind::Subtitle;
        out.packet.streamIndex = 2;
        out.packet.hasPts = true;
        out.packet.ptsNs = sent ? 3'000'000'000 : 1'000'000'000;
        out.packet.data = std::make_shared<const std::string>(
            reinterpret_cast<const char*>(sent ? clear : show), sent ? sizeof(clear) : sizeof(show));
        ++sent;
        return out;
    }
};

template<class Predicate>
bool waitForPgs(Predicate ready) {
    const auto limit = std::chrono::steady_clock::now() + 2s;
    while (!ready() && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(1ms);
    return ready();
}
} // namespace

/// A forced Blu-ray translation appears at 1 s. The next scene at 3 s
/// explicitly clears it. No old lettering should cover the new scene.
TEST_CASE("QA a PGS clear display set removes the previous translation") {
    PgsLane io;
    player::SubtitleService service(io, {});
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = 2;
    track.codecName = "hdmv_pgs_subtitle";
    track.forced = true;
    player::SelectionResult result;
    REQUIRE_MESSAGE(service.select({1, 1, 0}, track, result), result.error);
    REQUIRE(waitForPgs([&] { return service.state().selected == 2; }));
    io.available = 1;
    service.setClock({true, 2'000'000'000, true});
    REQUIRE(waitForPgs([&] { return service.frame().visible; }));
    const auto caption = service.frame();
    REQUIRE(caption.rgba.size() == 16);
    REQUIRE(caption.rgba[3] == 255);
    REQUIRE(caption.cueStartMs == 1000);

    io.available = 2;
    REQUIRE(waitForPgs([&] { return service.state().diagnostics.packetsDecoded == 2; }));
    const auto before = service.state().diagnostics.composeAttempts;
    service.setClock({true, 4'000'000'000, true});
    REQUIRE(waitForPgs([&] { return service.state().diagnostics.composeAttempts > before; }));
    const auto after = service.frame();
    CAPTURE(caption.cueEndMs);
    CAPTURE(service.state().diagnostics.cuesActive);
    CAPTURE(after.rgba.size());
    CHECK_FALSE(after.visible);
}
