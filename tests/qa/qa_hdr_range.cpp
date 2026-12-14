#include <doctest.h>

#include <nlohmann/json.hpp>
extern "C" {
#include <libavutil/pixfmt.h>
}

#include "player/playback_core.hpp"

/// A PQ remux specifies its light levels but leaves the video range unknown.
/// Starfish must not receive an explicit limited-range assertion by default.
TEST_CASE("QA unspecified HDR10 range stays unknown in the Starfish declaration") {
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "hevc";
    video.width = 3840;
    video.height = 2160;
    video.colorTransfer = AVCOL_TRC_SMPTE2084;
    video.colorPrimaries = AVCOL_PRI_BT2020;
    video.colorSpace = AVCOL_SPC_BT2020_NCL;
    video.colorRange = AVCOL_RANGE_UNSPECIFIED;
    video.hasContentLight = true;
    video.maxCLL = 1000;
    video.maxFALL = 400;
    const auto plan = player::planPlaybackRoute({video}, 0);
    if (!plan.playable()) {
        CHECK_FALSE(plan.error.empty());
        return;
    }
    const auto payload = player::buildHdrInfoPayload(plan.hdr);
    const auto json = nlohmann::json::parse(payload);
    REQUIRE(json.at("hdrType") == "HDR10");
    REQUIRE(json.at("sei").at("maxContentLightLevel") == 1000);
    const auto& vui = json.at("vui");
    CAPTURE(plan.hdr.colorRange);
    CAPTURE(payload);
    const bool declared = vui.contains("videoFullRangeFlag") && !vui.at("videoFullRangeFlag").is_null();
    CHECK_FALSE(declared);
}
