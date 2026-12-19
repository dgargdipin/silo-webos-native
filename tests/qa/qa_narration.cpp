#include <doctest.h>

#include "player/playback_core.hpp"

/// Play an English film with a separate described mix. The muxer kept
/// the track name but omitted the accessibility disposition. The E-AC3
/// narration should remain selectable without replacing the main dialogue.
TEST_CASE("QA title-only Audio Description cannot displace the default mix") {
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    player::StreamInfo main;
    main.kind = player::StreamKind::Audio;
    main.index = 1;
    main.language = "eng";
    main.defaultTrack = true;
    main.codecName = "ac3";
    main.channels = 6;
    main.sampleRate = 48000;
    auto described = main;
    described.index = 2;
    described.defaultTrack = false;
    described.codecName = "eac3";
    described.channels = 2;
    described.title = "English Audio Description";
    REQUIRE(player::planPlaybackRoute({video, main, described}, 0, 2).audio.streamIndex == 2);
    auto flagged = described;
    flagged.visualImpaired = true;
    flagged.role = player::classifyStreamRole(false, false, true);
    REQUIRE(player::planPlaybackRoute({video, main, flagged}, 0).audio.streamIndex == 1);
    const auto route = player::planPlaybackRoute({video, main, described}, 0);
    CAPTURE(described.title);
    CAPTURE(route.audio.wireCodec);
    if (route.playable()) CHECK(route.audio.streamIndex == main.index);
    else CHECK(route.disposition == player::RouteDisposition::AudioChoiceRequired);
}
