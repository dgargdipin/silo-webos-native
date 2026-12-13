#include <doctest.h>

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "platform/frame_png.hpp"
#include "platform/software_frame.hpp"
#include "ui/focus.hpp"
#include "ui/layout.hpp"
#include "ui/paint.hpp"
#include "ui/shell_paint.hpp"
#include "ui/text_layout.hpp"

namespace {

ui::Element box(std::string id, ui::Rect rect, ui::Rgb color, bool visible = true) {
    ui::Element e;
    e.id = std::move(id);
    e.rect = rect;
    e.clip = ui::Rect{0, 0, 100, 100};
    e.visible = visible;
    e.style.background = color;
    return e;
}

ui::FocusPose neutralPose(std::string_view) { return ui::FocusPose{}; }

} // namespace

TEST_CASE("m2 paint: preorder, visible only, clipped to element clip") {
    ui::Element root;
    root.id = "root";
    root.rect = ui::Rect{0, 0, 100, 100};
    root.clip = ui::Rect{0, 0, 100, 100};
    root.visible = true;
    root.style.background = ui::Rgb{1, 2, 3};
    root.children.push_back(box("a", ui::Rect{10, 10, 40, 40}, ui::Rgb{10, 0, 0}));
    root.children.push_back(box("hidden", ui::Rect{0, 0, 10, 10}, ui::Rgb{9, 9, 9}, false));
    root.children.push_back(box("over", ui::Rect{90, 90, 40, 40}, ui::Rgb{0, 20, 0}));

    const auto cmds = ui::buildPaintCommands(root);
    REQUIRE(cmds.size() == 3); // hidden emits nothing
    CHECK(cmds[0].rect == ui::Rect{0, 0, 100, 100});
    CHECK(cmds[1].rect == ui::Rect{10, 10, 40, 40});
    // Clipped to the element's clip rect, never drawn outside it.
    CHECK(cmds[2].rect == ui::Rect{90, 90, 10, 10});
}

TEST_CASE("m2 software frame: rasterizes clipped opaque rects in order") {
    std::vector<ui::PaintCommand> cmds = {
        {{0, 0, 4, 4}, ui::Rgb{255, 0, 0}},
        {{2, 2, 10, 10}, ui::Rgb{0, 255, 0}}, // clipped by the frame
    };
    const auto px = platform::rasterizeFrame(cmds, 4, 4);
    REQUIRE(px.size() == 4 * 4 * 4);
    auto at = [&](int x, int y) { return &px[((size_t)y * 4 + x) * 4]; };
    CHECK(at(0, 0)[0] == 255); // first fill
    CHECK(at(0, 0)[1] == 0);
    CHECK(at(3, 3)[1] == 255); // second fill wins where they overlap
    CHECK(at(3, 3)[3] == 255);
    // A zero-size frame is empty, never negative-sized.
    CHECK(platform::rasterizeFrame(cmds, 0, 0).empty());
}

TEST_CASE("m2 frame png: valid signature, dimensions and chunk trailer") {
    const std::vector<uint8_t> px(2 * 2 * 4, 0x7F);
    const std::string png = platform::encodePng(px, 2, 2);
    REQUIRE(png.size() > 8);
    CHECK(png.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0);
    CHECK(png.find("IHDR") == 12);
    // IHDR width/height are big-endian at bytes 16..23.
    CHECK((uint8_t)png[19] == 2);
    CHECK((uint8_t)png[23] == 2);
    CHECK(png.find("IEND") != std::string::npos);
    // Invalid geometry or a short buffer yields nothing, never a bad PNG.
    CHECK(platform::encodePng(px, 0, 2).empty());
    CHECK(platform::encodePng({}, 2, 2).empty());
}

TEST_CASE("m3 paint: text entry takes colour and origin and clips") {
    const ui::Rgb color{0x10, 0x20, 0x30};
    const ui::Rect clip{0, 0, 40, 40};
    std::vector<ui::PaintRect> paint;
    ui::appendTextRects(paint, "lo", 12, 8, clip, color, 3);
    REQUIRE(!paint.empty());
    int minX = std::numeric_limits<int>::max();
    int minY = std::numeric_limits<int>::max();
    for (const ui::PaintRect& r : paint) {
        CHECK(r.color == color);
        CHECK(ui::intersect(r.rect, clip) == r.rect);
        minX = std::min(minX, r.rect.x);
        minY = std::min(minY, r.rect.y);
    }
    // The pen starts at the origin; 'l' has ink from its second column (index
    // 1) on, so the leftmost run is one glyph column right of the origin.
    CHECK(minY == 8);
    CHECK(minX == 12 + 1 * ui::kDefaultTextScale);

    // An unknown byte paints the replacement glyph instead of nothing.
    std::vector<ui::PaintRect> replacement;
    ui::appendTextRects(replacement, "\xFF", 0, 0, clip, color, 3);
    CHECK(!replacement.empty());

    // A disjoint or empty clip emits nothing.
    std::vector<ui::PaintRect> none;
    ui::appendTextRects(none, "lo", 12, 8, ui::Rect{100, 100, 10, 10}, color, 3);
    CHECK(none.empty());
    ui::appendTextRects(none, "lo", 12, 8, ui::Rect{0, 0, 0, 0}, color, 3);
    CHECK(none.empty());
}

TEST_CASE("m3 overlay paint emits no full-canvas clear") {
    ui::Element root;
    root.id = "hud";
    root.rect = ui::Rect{0, 0, 1920, 1080};
    root.clip = root.rect;
    root.visible = true;
    ui::Element play = box("hud-play", ui::Rect{100, 900, 192, 72}, ui::Rgb{0, 0, 0});
    play.clip = root.rect;
    play.focusable = true;
    play.text = "Play";
    root.children.push_back(std::move(play));

    const ui::Rgb clear{0x12, 0x34, 0x56};
    const auto screen = ui::buildScreenPaint(root, "hud-play", neutralPose, clear);
    REQUIRE(!screen.empty());
    CHECK(screen.front().rect == ui::Rect{0, 0, 1920, 1080});
    CHECK(screen.front().color == clear);

    const auto overlay = ui::buildOverlayPaint(root, "hud-play", neutralPose);
    REQUIRE(!overlay.empty());
    // Same element rects without the canvas fill, so the video plane below
    // stays visible instead of being painted over.
    CHECK(overlay == std::vector<ui::PaintRect>(screen.begin() + 1, screen.end()));
    for (const ui::PaintRect& r : overlay) {
        CHECK(r.rect != ui::Rect{0, 0, 1920, 1080});
        CHECK(r.color != clear);
        CHECK(r.rect.w < 1920);
        CHECK(r.rect.h < 1080);
    }

    // An empty tree paints nothing at all in overlay mode.
    ui::Element empty;
    empty.id = "empty";
    empty.rect = root.rect;
    empty.clip = root.clip;
    empty.visible = true;
    CHECK(ui::buildOverlayPaint(empty, "", neutralPose).empty());
}
