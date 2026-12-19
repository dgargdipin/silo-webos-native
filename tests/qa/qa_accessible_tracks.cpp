#include <doctest.h>

#include <memory>
#include <string>

#include "player/playback_core.hpp"
#include "player/subtitle_decoder.hpp"

/// Open a TrueHD remux whose only other soundtrack is an AC3 descriptive
/// narration. A viewer who needs it should be able to choose it explicitly.
TEST_CASE("QA an audio description track remains selectable beside unsupported TrueHD") {
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/spike-truehd.mkv", error), error);
    auto streams = movie.streams();
    player::StreamInfo narration;
    narration.kind = player::StreamKind::Audio;
    narration.index = static_cast<int>(streams.size());
    narration.codecName = "ac3";
    narration.sampleRate = 48000;
    narration.channels = 2;
    narration.language = "eng";
    narration.visualImpaired = true;
    narration.role = player::classifyStreamRole(false, false, narration.visualImpaired);
    streams.push_back(narration);
    const auto chosen = player::planPlaybackRoute(streams, movie.durationNs(), narration.index);
    REQUIRE_MESSAGE(chosen.playable(), chosen.error);
    REQUIRE(chosen.audio.streamIndex == narration.index);
    const auto plan = player::planPlaybackRoute(streams, movie.durationNs());
    REQUIRE(plan.audioCandidates.size() == 2);
    REQUIRE_FALSE(plan.audioCandidates.front().supported);
    REQUIRE(plan.audioCandidates.back().role == player::StreamRole::AudioDescription);
    CAPTURE(plan.audioCandidates.back().supported);
    CAPTURE(plan.error);
    CAPTURE(plan.disposition == player::RouteDisposition::Unsupported);
    CHECK_FALSE(plan.audio.attached());
    CHECK(plan.disposition == player::RouteDisposition::AudioChoiceRequired);
}

/// A concert recording uses yellow bitmap captions to distinguish a singer.
/// Check the actual RGBA pixels handed to the compositor after XSUB decoding.
TEST_CASE("QA a yellow XSUB caption stays yellow after decoding") {
    player::StreamInfo track;
    track.index = 2;
    track.kind = player::StreamKind::Subtitle;
    track.codecName = "xsub";
    player::SubtitleDecoder decoder;
    std::string error;
    REQUIRE_MESSAGE(decoder.open(track, error), error);
    // DXSB timecodes, little-endian 2x2 rectangle at (10,10), second
    // field offset, four RGB palette entries, two runs of colour index 1.
    const unsigned char image[] = {
        2,0, 2,0, 10,0, 10,0, 11,0, 11,0, 13,0,
        0,0,0, 255,255,0, 255,255,255, 0,0,0,
        0x90, 0x90
    };
    std::string bytes = "[00:00:00.000-00:00:02.000]";
    bytes.append(reinterpret_cast<const char*>(image), sizeof(image));
    player::Packet packet;
    packet.kind = track.kind;
    packet.streamIndex = track.index;
    packet.hasPts = true;
    packet.durationNs = 2'000'000'000;
    packet.data = std::make_shared<const std::string>(bytes);
    player::DecodedSubtitle cue;
    REQUIRE(decoder.decode(packet, cue));
    REQUIRE(cue.bitmaps.size() == 1);
    const auto& pixels = cue.bitmaps.front().rgba;
    REQUIRE(pixels.size() == 16);
    const int red = pixels[0], green = pixels[1], blue = pixels[2], alpha = pixels[3];
    CAPTURE(red);
    CAPTURE(green);
    CAPTURE(blue);
    CAPTURE(alpha);
    CHECK(red == 255);
    CHECK(green == 255);
    CHECK(blue == 0);
    CHECK(alpha == 255);
}
