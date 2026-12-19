#include <doctest.h>

#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/codec_desc.h>
}

#include "player/playback_core.hpp"

/// Press Play on a DVD-Audio concert remux with a default lossless MLP
/// track and a separate AC3 compatibility mix. Only the viewer may switch.
TEST_CASE("QA a lossless MLP concert cannot default to the AC3 mix") {
    const auto* mlp = avcodec_descriptor_get(AV_CODEC_ID_MLP);
    REQUIRE(mlp);
    REQUIRE((mlp->props & AV_CODEC_PROP_LOSSLESS) != 0);
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    player::StreamInfo master;
    master.kind = player::StreamKind::Audio;
    master.index = 1;
    master.defaultTrack = true;
    master.codecName = mlp->name;
    master.channels = 6;
    master.sampleRate = 96000;
    master.language = "eng";
    auto compatibility = master;
    compatibility.index = 2;
    compatibility.defaultTrack = false;
    compatibility.codecName = "ac3";
    compatibility.sampleRate = 48000;
    const std::vector<player::StreamInfo> streams{video, master, compatibility};
    REQUIRE(player::planPlaybackRoute(streams, 0, compatibility.index).playable());
    const auto plan = player::planPlaybackRoute(streams, 0);
    CAPTURE(master.codecName);
    CAPTURE(plan.audio.wireCodec);
    if (plan.playable()) CHECK(plan.audio.streamIndex == master.index);
    else CHECK_FALSE(plan.error.empty());
}
