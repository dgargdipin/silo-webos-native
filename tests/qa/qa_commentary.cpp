#include <doctest.h>

#include "player/playback_core.hpp"

/// Press Play on a movie with default 5.1 AAC and stereo AC3 titled
/// "Director's Commentary". The muxer wrote the title but no COMMENT flag.
TEST_CASE("QA commentary identified only by its title cannot replace the default programme") {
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
    main.title = "Original 5.1";
    main.defaultTrack = true;
    main.codecName = "aac";
    main.channels = 6;
    main.sampleRate = 48000;
    auto commentary = main;
    commentary.index = 2;
    commentary.title = "Director's Commentary";
    commentary.defaultTrack = false;
    commentary.codecName = "ac3";
    commentary.channels = 2;

    const std::vector<player::StreamInfo> streams{video, main, commentary};
    REQUIRE(player::planPlaybackRoute(streams, 0, main.index).playable());
    REQUIRE(player::planPlaybackRoute(streams, 0, commentary.index).playable());
    const auto plan = player::planPlaybackRoute(streams, 0);
    if (plan.disposition == player::RouteDisposition::AudioChoiceRequired) {
        CHECK_FALSE(plan.audio.attached());
        return;
    }
    REQUIRE_MESSAGE(plan.playable(), plan.error);
    CAPTURE(commentary.title);
    CAPTURE(plan.audio.wireCodec);
    CHECK(plan.audio.streamIndex == main.index);
}
