// Host model of the V1 playback composite and capture policy: playback clears
// transparent, capture never puts the shell paint or the version texture back
// over the exported video plane.
#include <doctest.h>

#include <vector>

#include "platform/surface.hpp"

namespace {

const std::vector<ui::PaintRect> kShellPaint = {
    {ui::Rect{0, 0, 1920, 1080}, ui::Rgb{0x12, 0x34, 0x56}},
    {ui::Rect{96, 136, 168, 104}, ui::Rgb{0x31, 0x54, 0x71}},
};

const std::vector<ui::PaintRect> kHudPaint = {
    {ui::Rect{600, 900, 720, 120}, ui::Rgb{0x10, 0x20, 0x30}},
};

} // namespace

TEST_CASE("v1 playback clear is transparent black") {
    // Premultiplied compositing: alpha 0 with non-zero RGB would add light.
    CHECK(platform::kPlaybackClearR == 0x00);
    CHECK(platform::kPlaybackClearG == 0x00);
    CHECK(platform::kPlaybackClearB == 0x00);
}

TEST_CASE("v1 overlay rects map to their exact pixels") {
    const platform::ClipRect full = platform::clipRect(0, 0, 1920, 1080, 1920, 1080);
    CHECK(full.x0 == -1.0f);
    CHECK(full.y0 == -1.0f);
    CHECK(full.x1 == 1.0f);
    CHECK(full.y1 == 1.0f);

    // y down on the canvas, y up in clip space: the top edge is the larger y.
    const platform::ClipRect q = platform::clipRect(100, 200, 300, 100, 1920, 1080);
    CHECK(q.x0 == doctest::Approx(-1.0f + 2.0f * 100 / 1920));
    CHECK(q.x1 == doctest::Approx(-1.0f + 2.0f * 400 / 1920));
    CHECK(q.y0 == doctest::Approx(1.0f - 2.0f * 300 / 1080));
    CHECK(q.y1 == doctest::Approx(1.0f - 2.0f * 200 / 1080));
    CHECK(q.y1 > q.y0);
}

TEST_CASE("v1 capture after playback redraws nothing") {
    // The shell frame is still the stored paint when playback starts; capture
    // must not replay it (or the version texture) over the video plane.
    const platform::CaptureRedraw redraw =
        platform::captureRedraw(platform::FrameSource::Playback, kShellPaint);
    CHECK_FALSE(redraw.versionText);
    CHECK(redraw.paint.empty());
}

TEST_CASE("v1 capture keeps the M2 shell and hello redraw paths") {
    const platform::CaptureRedraw shell =
        platform::captureRedraw(platform::FrameSource::Shell, kHudPaint);
    CHECK_FALSE(shell.versionText);
    REQUIRE(shell.paint.size() == kHudPaint.size());
    for (size_t i = 0; i < kHudPaint.size(); ++i) CHECK(shell.paint[i] == kHudPaint[i]);

    const platform::CaptureRedraw hello =
        platform::captureRedraw(platform::FrameSource::Hello, kHudPaint);
    CHECK(hello.versionText);
    CHECK(hello.paint.empty());
}
