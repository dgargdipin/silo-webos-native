#include <doctest.h>

#include "platform/frame_png.hpp"
#include "platform/software_frame.hpp"
#include "ui/layout.hpp"
#include "ui/paint.hpp"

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
