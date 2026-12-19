#include <doctest.h>

extern "C" {
#include <libavcodec/avcodec.h>
}

#include "player/demuxer.hpp"
#include "player/subtitle_decoder.hpp"

/// Turn on the forced PGS track for foreign dialogue in a Blu-ray remux.
/// The decoder installed for that codec must open under the demuxer's name.
TEST_CASE("QA forced PGS can use the installed Blu-ray subtitle decoder") {
    constexpr auto id = AV_CODEC_ID_HDMV_PGS_SUBTITLE;
    const AVCodec* installed = avcodec_find_decoder(id);
    REQUIRE(installed);
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = 3;
    track.forced = true;
    track.codecName = avcodec_get_name(id); // Demuxer::finishOpen
    REQUIRE(player::SubtitleDecoder::isBitmapCodecName(track.codecName));

    player::SubtitleDecoder decoder;
    std::string error;
    auto control = track;
    control.codecName = installed->name;
    REQUIRE_MESSAGE(decoder.open(control, error), error);
    REQUIRE(decoder.isBitmapCodec());
    CAPTURE(control.codecName);
    CAPTURE(track.codecName);
    const bool opened = decoder.open(track, error);
    CAPTURE(error);
    CHECK(opened);
}
