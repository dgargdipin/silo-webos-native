#include <doctest.h>

#include <nlohmann/json.hpp>

#include "player/playback_core.hpp"

/// Play an HLG sports recording with full-range BT.2020 colour signalling but
/// no mastering display or content light SEI. Keep the known VUI in setHdrInfo.
TEST_CASE("QA HLG colour signalling survives the absence of static mastering metadata") {
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "hevc";
    video.width = 3840;
    video.height = 2160;
    video.fpsRate = 50;
    video.fpsScale = 1;
    video.colorTransfer = 18; // HLG
    video.colorPrimaries = 9; // BT.2020
    video.colorSpace = 9;     // BT.2020 non-constant luminance
    video.colorRange = 2;     // full

    const auto route = player::planPlaybackRoute({video}, 0);
    REQUIRE(route.playable());
    const auto payload = player::buildHdrInfoPayload(route.hdr);
    CAPTURE(payload);
    const auto json = nlohmann::json::parse(payload);
    REQUIRE(json.at("hdrType") == "HLG");
    REQUIRE(json.contains("vui"));
    const auto& vui = json.at("vui");
    CHECK(vui.at("transferCharacteristics") == video.colorTransfer);
    CHECK(vui.at("colorPrimaries") == video.colorPrimaries);
    CHECK(vui.at("matrixCoeffs") == video.colorSpace);
    CHECK(vui.at("videoFullRangeFlag") == true);
}
