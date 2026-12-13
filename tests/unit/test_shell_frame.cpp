#include <doctest.h>

#include <chrono>

#include "platform/frame_png.hpp"
#include "platform/software_frame.hpp"
#include "ui/shell.hpp"
#include "ui/shell_paint.hpp"

using namespace std::chrono_literals;

namespace {

constexpr ui::Rgb kClear{0x12, 0x34, 0x56};

const uint8_t* at(const std::vector<uint8_t>& px, int x, int y, int w) {
    return &px[((size_t)y * w + x) * 4];
}

} // namespace

TEST_CASE("m2 shell paints the exact sampled frame") {
    ui::Shell shell{ui::FrameTime{}};
    const ui::FrameTime settled = ui::FrameTime{} + 120ms;

    auto paint = ui::buildShellPaint(shell, settled, kClear);
    auto px = platform::rasterizeShell(1920, 1080, paint);
    REQUIRE(px.size() == 1920u * 1080u * 4u);
    // Focused button is #315471 at its lifted position; elsewhere is clear.
    CHECK(at(px, 96, 136, 1920)[0] == 0x31);
    CHECK(at(px, 96, 136, 1920)[1] == 0x54);
    CHECK(at(px, 96, 136, 1920)[2] == 0x71);
    CHECK(at(px, 310, 136, 1920)[0] == kClear.r);

    const ui::Rect before = ui::findElement(shell.root(), "shell-one")->rect;

    REQUIRE(shell.handleKey(ui::RemoteKey::Right, settled));
    const ui::FrameTime after = settled + 120ms;
    paint = ui::buildShellPaint(shell, after, kClear);
    px = platform::rasterizeShell(1920, 1080, paint);
    // Focus swapped: the old button is no longer lifted/painted there.
    CHECK(at(px, 96, 136, 1920)[0] == kClear.r);
    CHECK(at(px, 310, 136, 1920)[0] == 0x31);
    // Animation never changes logical geometry.
    CHECK(ui::findElement(shell.root(), "shell-one")->rect == before);
    CHECK(before == ui::Rect{88, 144, 192, 72});
}

TEST_CASE("m2 shell paint clips to the canvas") {
    const std::vector<ui::PaintRect> paint = {
        {ui::Rect{-10, -10, 50, 50}, ui::Rgb{255, 0, 0}},
        {ui::Rect{15, 15, 50, 50}, ui::Rgb{0, 255, 0}},
    };
    const auto px = platform::rasterizeShell(20, 20, paint);
    REQUIRE(px.size() == 20u * 20u * 4u);
    CHECK(at(px, 0, 0, 20)[0] == 255);
    CHECK(at(px, 19, 19, 20)[1] == 255);
    CHECK(platform::rasterizeShell(0, 0, paint).empty());
}

TEST_CASE("m2 shell frame encodes a valid 1920x1080 png") {
    const std::vector<uint8_t> px(1920u * 1080u * 4u, 0x10);
    const std::string png = platform::encodeFramePng(px, 1920, 1080);
    REQUIRE(png.size() > 8);
    CHECK(png.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0);
    CHECK(png.find("IHDR") == 12);
    CHECK((uint8_t)png[16] == 0); // width 1920 = 0x00000780
    CHECK((uint8_t)png[17] == 0);
    CHECK((uint8_t)png[18] == 0x07);
    CHECK((uint8_t)png[19] == 0x80);
    CHECK((uint8_t)png[20] == 0); // height 1080 = 0x00000438
    CHECK((uint8_t)png[21] == 0);
    CHECK((uint8_t)png[22] == 0x04);
    CHECK((uint8_t)png[23] == 0x38);
}
