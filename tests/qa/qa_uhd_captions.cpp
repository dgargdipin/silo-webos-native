#include <doctest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "player/subtitle_service.hpp"
#include "tests/support/scripted_media_io.hpp"

namespace {
struct UhdCaptions final : testsupport::ScriptedMediaIo {
    std::atomic<bool> available{false};
    bool selectSubtitle(player::AttemptKey, int index) override { return index == 2; }
    player::SubtitleIoState subtitleState() const override {
        return {.key = {1, 1, 1}, .streamIndex = 2};
    }
    std::optional<player::IoSubtitlePacket> pollSubtitlePacket() override {
        if (!available.exchange(false)) return std::nullopt;
        // The PGS presentation composition declares 3840x2160. Use a
        // small white marker at (1600,1800) for the bottom translation.
        static constexpr unsigned char show[] = {
            0x16,0,19, 15,0,8,112,0x10,0,0,0x80,0,0,1, 0,0,0,0x40,6,64,7,8,
            0x17,0,10, 1,0,6,64,7,8,0,2,0,2,
            0x14,0,7, 0,0,1,235,128,128,255,
            0x15,0,19, 0,0,0,0xc0,0,0,12,0,2,0,2, 1,1,0,0,1,1,0,0,
            0x80,0,0
        };
        player::IoSubtitlePacket out;
        out.key = subtitleState().key;
        out.packet.kind = player::StreamKind::Subtitle;
        out.packet.streamIndex = 2;
        out.packet.hasPts = true;
        out.packet.ptsNs = 60'000'000'000;
        out.packet.durationNs = 3'000'000'000;
        out.packet.data = std::make_shared<const std::string>(
            reinterpret_cast<const char*>(show), sizeof(show));
        return out;
    }
};
} // namespace

/// The first forced translation in a UHD remux comes a minute in.
/// Its canvas is specified in the PGS packet, even if the opening probe
/// did not see a caption. It must still fit on the 1080p overlay.
TEST_CASE("QA a late UHD translation fits when only PGS supplies the canvas") {
    using namespace std::chrono;
    for (bool known : {true, false}) {
        UhdCaptions io;
        player::SubtitleService service(io, {.displayWidth = 1920, .displayHeight = 1080,
                                             .videoWidth = 3840, .videoHeight = 2160});
        player::StreamInfo track;
        track.kind = player::StreamKind::Subtitle;
        track.index = 2;
        track.codecName = "hdmv_pgs_subtitle";
        track.forced = true;
        if (known) {
            track.width = 3840;
            track.height = 2160;
        }
        player::SelectionResult result;
        REQUIRE_MESSAGE(service.select({1, 1, 0}, track, result), result.error);
        const auto limit = steady_clock::now() + 2s;
        while (service.state().selected != 2 && steady_clock::now() < limit)
            std::this_thread::sleep_for(1ms);
        REQUIRE_MESSAGE(service.state().selected == 2, service.state().errorDetail);
        io.available = true;
        service.setClock({true, 61'000'000'000, true});
        while (!service.state().diagnostics.cuesActive && steady_clock::now() < limit)
            std::this_thread::sleep_for(1ms);
        const auto state = service.state();
        REQUIRE(state.diagnostics.cuesActive == 1);
        const auto frame = service.frame();
        CAPTURE(known);
        CAPTURE(state.diagnostics.packetsDecoded);
        CAPTURE(state.diagnostics.cuesActive);
        CAPTURE(frame.rgba.size());
        REQUIRE(frame.visible);
        CHECK(frame.x == 800);
        CHECK(frame.y == 900);
        CHECK(frame.rgba.at(3) == 255);
    }
}
