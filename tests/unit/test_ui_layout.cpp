#include <doctest.h>

#include "home_layout_fixture.hpp"
#include "ui/layout.hpp"

namespace {

ui::Rect rectOf(const ui::Element& root, const char* id) {
    const ui::Element* e = ui::findElement(root, id);
    REQUIRE(e != nullptr);
    return e->rect;
}

bool visibleOf(const ui::Element& root, const char* id) {
    const ui::Element* e = ui::findElement(root, id);
    REQUIRE(e != nullptr);
    return e->visible;
}

ui::Element row101(int width, bool withGaps = true) {
    ui::Element row;
    row.id = "row";
    row.style.flow = ui::Flow::Row;
    row.style.gap = withGaps ? 5 : 0;
    ui::Element fixed;
    fixed.id = "fixed";
    fixed.style.width = ui::AxisSize{30};
    row.children.push_back(std::move(fixed));
    for (const char* id : {"flex-a", "flex-b"}) {
        ui::Element f;
        f.id = id;
        f.style.width = ui::AxisSize{std::nullopt, 10}; // flexible, min 10
        row.children.push_back(std::move(f));
    }
    (void)width;
    return row;
}

} // namespace

TEST_CASE("m2 layout uses Home dimensions") {
    ui::Element home = m2test::makeHomeLayoutFixture();
    ui::solveLayout(home, ui::LayoutConstraints{1920, 1080});

    CHECK(home.rect == ui::Rect{0, 0, 1920, 1080});
    CHECK(rectOf(home, "hero") == ui::Rect{88, 0, 1744, 516});
    CHECK(rectOf(home, "posters") == ui::Rect{88, 540, 1744, 390});
    CHECK(rectOf(home, "poster-a") == ui::Rect{88, 540, 260, 390});
    CHECK(rectOf(home, "poster-b") == ui::Rect{372, 540, 260, 390});
    CHECK(rectOf(home, "landscapes") == ui::Rect{88, 954, 1744, 200});
    CHECK(rectOf(home, "landscape-a") == ui::Rect{88, 954, 360, 200});
    CHECK(rectOf(home, "landscape-b") == ui::Rect{472, 954, 360, 200});
    // The landscape row overflows the 1080 canvas: logical rect kept,
    // effective visibility limited by the canvas clip (126px visible).
    CHECK(ui::intersect(rectOf(home, "landscapes"), home.clip).h == 126);

    // Deterministic: a second solve yields identical geometry.
    ui::Element home2 = m2test::makeHomeLayoutFixture();
    ui::solveLayout(home2, ui::LayoutConstraints{1920, 1080});
    CHECK(home2.rect == home.rect);
    CHECK(rectOf(home2, "poster-b") == rectOf(home, "poster-b"));
    CHECK(rectOf(home2, "landscape-b") == rectOf(home, "landscape-b"));
}

TEST_CASE("m2 layout clips overflow and divides remainder") {
    ui::Element row = row101(101);
    ui::solveLayout(row, ui::LayoutConstraints{101, 40});
    CHECK(rectOf(row, "fixed").w == 30);
    CHECK(rectOf(row, "flex-a").w == 31); // 61 remainder: earlier child wins odd pixel
    CHECK(rectOf(row, "flex-b").w == 30);
    CHECK(visibleOf(row, "fixed"));
    CHECK(visibleOf(row, "flex-a"));
    CHECK(visibleOf(row, "flex-b"));

    // Too narrow: flexible children keep their minimum but fall outside
    // the viewport, so they are not effectively visible; the fixed child's
    // geometry is unchanged.
    ui::Element narrow = row101(35);
    ui::solveLayout(narrow, ui::LayoutConstraints{35, 40});
    CHECK(rectOf(narrow, "fixed") == ui::Rect{0, 0, 30, 40});
    CHECK(rectOf(narrow, "flex-a").w == 10);
    CHECK(rectOf(narrow, "flex-b").w == 10);
    CHECK_FALSE(visibleOf(narrow, "flex-a"));
    CHECK_FALSE(visibleOf(narrow, "flex-b"));

    // Hiding the parent hides all descendants but keeps their rects.
    narrow.style.visible = false;
    ui::solveLayout(narrow, ui::LayoutConstraints{35, 40});
    CHECK_FALSE(visibleOf(narrow, "fixed"));
    CHECK_FALSE(visibleOf(narrow, "flex-a"));
    CHECK(rectOf(narrow, "fixed") == ui::Rect{0, 0, 30, 40});
}

TEST_CASE("m2 layout handles degenerate inputs") {
    // Zero viewport: no negative geometry.
    ui::Element zero;
    zero.id = "zero";
    zero.style.width = ui::AxisSize{100};
    zero.style.height = ui::AxisSize{100};
    ui::solveLayout(zero, ui::LayoutConstraints{0, 0});
    CHECK(zero.rect == ui::Rect{0, 0, 0, 0});

    // Excessive padding clamps to the content extent, never negative.
    ui::Element padded;
    padded.id = "padded";
    padded.style.padding = ui::Insets{500, 500, 500, 500};
    ui::Element child;
    child.id = "child";
    child.style.width = ui::AxisSize{50};
    child.style.height = ui::AxisSize{50};
    padded.children.push_back(std::move(child));
    ui::solveLayout(padded, ui::LayoutConstraints{100, 100});
    CHECK(rectOf(padded, "child") == ui::Rect{50, 50, 50, 50});

    // Negative gap is treated as zero.
    ui::Element negGap;
    negGap.id = "neg";
    negGap.style.flow = ui::Flow::Row;
    negGap.style.gap = -10;
    for (const char* id : {"n1", "n2"}) {
        ui::Element c;
        c.id = id;
        c.style.width = ui::AxisSize{20};
        negGap.children.push_back(std::move(c));
    }
    ui::solveLayout(negGap, ui::LayoutConstraints{100, 20});
    CHECK(rectOf(negGap, "n1").x == 0);
    CHECK(rectOf(negGap, "n2").x == 20);
}
