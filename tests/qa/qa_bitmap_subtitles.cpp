#include <doctest.h>

#include <string>

#include "player/subtitle_compositor.hpp"

/// A 720p movie carries a 1080p bitmap subtitle. A long line fits inside
/// the authored canvas, including the last word marked here in yellow.
TEST_CASE("QA downscaling a bitmap subtitle keeps its final word on screen") {
    player::SubtitleCompositor compositor;
    player::SubtitleError error{};
    std::string detail;
    REQUIRE_MESSAGE(compositor.open({.canvasWidth = 1280, .canvasHeight = 720,
                                     .sourceWidth = 1920, .sourceHeight = 1080},
                                    error, detail), detail);
    player::SubtitleBitmapRect cue;
    cue.x = 210;
    cue.y = 900;
    cue.w = 1500;
    cue.h = 90;
    cue.startMs = 1000;
    cue.durationMs = 2000;
    cue.rgba.assign(cue.w * cue.h * 4, 255);
    for (int y = 0; y < cue.h; ++y)
        for (int x = cue.w - 150; x < cue.w; ++x)
            cue.rgba[(y * cue.w + x) * 4 + 2] = 0;
    REQUIRE_MESSAGE(compositor.addBitmapCue(cue, error, detail), detail);
    const auto frame = compositor.render(2'000'000'000);
    REQUIRE(frame.visible);
    REQUIRE(frame.x == 140);
    REQUIRE(frame.y == 600);
    size_t yellowPixels = 0;
    for (size_t i = 0; i + 3 < frame.rgba.size(); i += 4)
        if (frame.rgba[i] && frame.rgba[i + 1] && !frame.rgba[i + 2] && frame.rgba[i + 3])
            ++yellowPixels;
    CAPTURE(frame.width);
    CAPTURE(frame.height);
    CHECK(yellowPixels > 0);
    CHECK(frame.width == 1000);
    CHECK(frame.height == 60);
}
