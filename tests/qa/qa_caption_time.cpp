#include <doctest.h>

#include <memory>
#include <string>

#include "player/demuxer.hpp"
#include "player/subtitle_decoder.hpp"

/// Watch a DivX recording with bitmap subtitles at the one-minute mark.
/// The embedded DXSB interval and packet PTS agree. The caption should
/// start at 60 seconds and disappear at 62 seconds.
TEST_CASE("QA XSUB timecodes stay in sync after the opening minute") {
    player::StreamInfo track;
    track.index = 2;
    track.kind = player::StreamKind::Subtitle;
    track.codecName = "xsub";
    player::SubtitleDecoder decoder;
    std::string error;
    REQUIRE_MESSAGE(decoder.open(track, error), error);
    const auto decode = [&](bool withPts) {
        // A 2x2 white caption, including both interlaced fields.
        const unsigned char image[] = {
            2,0, 2,0, 10,0, 10,0, 11,0, 11,0, 13,0,
            0,0,0, 255,255,255, 0,0,0, 0,0,0, 0x90,0x90
        };
        std::string bytes = "[00:01:00.000-00:01:02.000]";
        bytes.append(reinterpret_cast<const char*>(image), sizeof(image));
        player::Packet packet;
        packet.kind = track.kind;
        packet.streamIndex = track.index;
        packet.hasPts = withPts;
        if (withPts) packet.ptsNs = 60'000'000'000LL;
        packet.durationNs = 2'000'000'000;
        packet.data = std::make_shared<const std::string>(bytes);
        player::DecodedSubtitle cue;
        REQUIRE(decoder.decode(packet, cue));
        CAPTURE(packet.hasPts);
        CAPTURE(packet.ptsNs);
        CAPTURE(decoder.packetsSkipped());
        REQUIRE(cue.bitmaps.size() == 1);
        return cue.bitmaps.front();
    };
    // Prove the same bytes decode at the authored time without a packet timestamp.
    const auto control = decode(false);
    REQUIRE(control.startMs == 60'000);
    REQUIRE(control.durationMs == 2000);
    const auto caption = decode(true);
    CAPTURE(caption.durationMs);
    CHECK(caption.startMs == 60'000);
    CHECK(caption.durationMs == 2000);
}
