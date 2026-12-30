#include <doctest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "nlohmann/json.hpp"
#include "player/earc_audio_webos.hpp"
#include "player/load_payload.hpp"
#include "player/truehd_mat_packer.hpp"

namespace {

// Build a synthetic valid TrueHD access unit (major sync or minor sync) with
// the given frameTime and rateBits (0 = 48kHz, 8 = 44.1kHz).
std::vector<std::uint8_t> makeTrueHdUnit(bool majorSync, std::uint16_t frameTime,
                                         std::size_t size, int rateBits = 0) {
    std::vector<std::uint8_t> buf(size, 0x55);
    const std::uint16_t words = static_cast<std::uint16_t>(size / 2);
    buf[0] = static_cast<std::uint8_t>((words >> 8) & 0x0F);
    buf[1] = static_cast<std::uint8_t>(words & 0xFF);
    buf[2] = static_cast<std::uint8_t>((frameTime >> 8) & 0xFF);
    buf[3] = static_cast<std::uint8_t>(frameTime & 0xFF);
    if (majorSync) {
        buf[4] = 0xF8;
        buf[5] = 0x72;
        buf[6] = 0x6F;
        buf[7] = 0xBA;
        buf[8] = static_cast<std::uint8_t>((rateBits & 0x0F) << 4);
        buf[29] = 0x00; // no extension header
    }
    return buf;
}

struct EarcOverrideGuard {
    explicit EarcOverrideGuard(bool enabled) { player::setEarcTrueHdTestOverride(enabled); }
    ~EarcOverrideGuard() { player::setEarcTrueHdTestOverride(std::nullopt); }
};

} // namespace

TEST_CASE("TrueHdMatPacker ignores minor frames until first major sync and emits wire-ready 61440-byte MAT frames") {
    player::TrueHdMatPacker packer;

    // Minor sync before major sync must be ignored cleanly (seek safety).
    const auto minorEarly = makeTrueHdUnit(false, 0, 1024);
    CHECK_FALSE(packer.pushAccessUnit(minorEarly.data(), minorEarly.size(), 100'000'000LL));
    CHECK_FALSE(packer.hasMajorSync());
    CHECK_FALSE(packer.hasOutput());

    // Feed 30 frames at 48 kHz (frameTime advances by 40 samples per AU -> 2560 bytes/AU;
    // 24 AUs = 61,440 bytes = 1 full MAT 2.0 frame).
    std::uint16_t ft = 0;
    std::int64_t pts = 1'000'000'000LL;
    for (int i = 0; i < 30; ++i) {
        const auto au = makeTrueHdUnit(i == 0, ft, 1200, 0);
        packer.pushAccessUnit(au.data(), au.size(), pts);
        ft = static_cast<std::uint16_t>(ft + 40);
        pts += 833'333LL; // 40 / 48000 s
    }

    REQUIRE(packer.hasMajorSync());
    REQUIRE(packer.outputRate() == 192000u);
    REQUIRE(packer.hasOutput());

    const auto& frame = packer.frontOutput();
    REQUIRE(frame.bytes.size() == player::TrueHdMatPacker::kMatFrameSize);
    CHECK(frame.outputRate == 192000u);
    CHECK(frame.ptsNs == 1'000'000'000LL);

    // Wire-ready S16LE IEC 61937 TrueHD header (BE preamble words).
    CHECK(frame.bytes[0] == 0xF8);
    CHECK(frame.bytes[1] == 0x72);
    CHECK(frame.bytes[2] == 0x4E);
    CHECK(frame.bytes[3] == 0x1F);
    CHECK(frame.bytes[4] == 0x00);
    CHECK(frame.bytes[5] == 0x16);
    CHECK(frame.bytes[6] == 0xEF);
    CHECK(frame.bytes[7] == 0xF0);

    // MAT start code at offset 8.
    CHECK(frame.bytes[8] == 0x07);
    CHECK(frame.bytes[9] == 0x9E);
    CHECK(frame.bytes[10] == 0x00);
    CHECK(frame.bytes[11] == 0x03);

    // MAT middle code at offset 30708 + 8 = 30716.
    CHECK(frame.bytes[30716] == 0xC3);
    CHECK(frame.bytes[30717] == 0xC1);
    CHECK(frame.bytes[30718] == 0x42);
    CHECK(frame.bytes[30719] == 0x49);

    // MAT end code at offset 61440 - 24 = 61416.
    CHECK(frame.bytes[61416] == 0xC3);
    CHECK(frame.bytes[61417] == 0xC2);
    CHECK(frame.bytes[61418] == 0xC0);
    CHECK(frame.bytes[61419] == 0xC4);
    CHECK(frame.bytes[61430] == 0x97);
    CHECK(frame.bytes[61431] == 0x11);
}

TEST_CASE("TrueHdMatPacker selects 176400 Hz output rate for 44.1 kHz family") {
    player::TrueHdMatPacker packer;
    const auto major44 = makeTrueHdUnit(true, 0, 1200, 8);
    packer.pushAccessUnit(major44.data(), major44.size(), 0);
    CHECK(packer.hasMajorSync());
    CHECK(packer.outputRate() == 176400u);
}

TEST_CASE("buildNativeAudioRoute selects TRUEHD_EARC and LoadSpec disables Starfish audio when eARC TrueHD is available") {
    player::StreamInfo thd;
    thd.index = 1;
    thd.kind = player::StreamKind::Audio;
    thd.codecName = "truehd";
    thd.profile = 30; // AV_PROFILE_TRUEHD_ATMOS
    thd.channels = 8;
    thd.sampleRate = 48000;
    thd.title = "English TrueHD Atmos 7.1";

    {
        EarcOverrideGuard off(false);
        const auto fallback = player::buildNativeAudioRoute(thd);
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
        REQUIRE(fallback.supported);
        CHECK_FALSE(fallback.route.earcBypass);
        CHECK(fallback.route.softwareOutput);
        CHECK(fallback.route.wireCodec == "AC3");
        CHECK_FALSE(fallback.route.immersiveAtmos);
        CHECK(player::audioStreamPriority(thd) == 1);
        const auto opt = nlohmann::json::parse(fallback.route.optInfoJson);
        CHECK(opt["ac3PlusInfo"]["channels"] == 6);
        CHECK(opt["ac3PlusInfo"]["frequency"] == 48.0);
#else
        CHECK_FALSE(fallback.supported);
        CHECK_FALSE(fallback.route.earcBypass);
#endif
    }

    {
        EarcOverrideGuard on(true);
        const auto ok = player::buildNativeAudioRoute(thd);
        REQUIRE(ok.supported);
        CHECK(ok.route.earcBypass);
        CHECK(ok.route.wireCodec == "TRUEHD_EARC");
        CHECK(ok.route.immersiveAtmos);
        CHECK(player::audioRouteError(ok.route).empty());
        CHECK(player::audioStreamPriority(thd) == 11);

        player::LoadSpec spec;
        spec.videoCodec = "H265";
        spec.audioCodec = ok.route.wireCodec;
        spec.needAudio = false;
        spec.earcBypass = ok.route.earcBypass;
        spec.width = 3840;
        spec.height = 2160;
        const auto parsed = nlohmann::json::parse(player::buildLoadPayload(spec));
        const auto& arg = parsed["args"][0];
        CHECK(arg["option"]["needAudio"] == false);
        CHECK_FALSE(arg["option"]["externalStreamingInfo"]["contents"]["codec"].contains("audio"));
    }
}
