#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "ui/home_screen.hpp"
#include "ui/paint.hpp"
#include "ui/theme.hpp"

namespace {

using ui::FrameTime;
using ui::HomeCard;
using ui::HomeModel;
using ui::HomeScreen;
using ui::RemoteKey;
using Kind = ui::HomeScreen::Result::Kind;

const FrameTime kNow{};

HomeCard card(std::string id, std::string title, std::string subtitle,
              std::optional<float> progress = std::nullopt, std::string badge = {}) {
    return HomeCard{std::move(id), std::move(title), std::move(subtitle), progress,
                    std::move(badge)};
}

std::vector<HomeCard> cards(const std::string& prefix, int count) {
    std::vector<HomeCard> out;
    for (int i = 0; i < count; ++i)
        out.push_back(card(prefix + std::to_string(i), "Title " + std::to_string(i),
                           "S1 E" + std::to_string(i + 1)));
    return out;
}

HomeScreen::Result press(HomeScreen& screen, RemoteKey key) { return screen.handleKey(key, kNow); }

bool inTree(const HomeScreen& screen, const std::string& id) {
    return ui::findElement(screen.root(), id) != nullptr;
}

// Exactly one visible focus: the focused id names one enabled, focusable,
// visible element inside the 1920x1080 safe area.
void checkFocus(const HomeScreen& screen) {
    const std::string& id = screen.focusedId();
    REQUIRE_FALSE(id.empty());
    int matched = 0;
    ui::visitPreorder(screen.root(), [&](const ui::Element& e, const ui::Element*) {
        if (e.id == id && e.visible && e.focusable && e.enabled) ++matched;
    });
    CHECK(matched == 1);
    const ui::Element* e = ui::findElement(screen.root(), id);
    REQUIRE(e != nullptr);
    CHECK(e->rect.x >= 88);
    CHECK(e->rect.x + e->rect.w <= 1920 - 88);
    CHECK(e->rect.y >= 0);
    CHECK(e->rect.y + e->rect.h <= 1080);
}

} // namespace

TEST_CASE("m3 home screen rails navigate with clamped edges") {
    HomeModel model;
    model.continueWatching = cards("cw-", 3);
    model.recentlyAdded = cards("ra-", 2);

    HomeScreen screen(model, kNow);
    CHECK(screen.focusedId() == "home-cw-0");
    checkFocus(screen);

    // The hero follows the focus but is never focusable itself.
    const ui::Element* hero = ui::findElement(screen.root(), "home-hero");
    REQUIRE(hero != nullptr);
    CHECK_FALSE(hero->focusable);
    CHECK(ui::findElement(screen.root(), "home-hero-title")->text == "Title 0");
    CHECK(ui::findElement(screen.root(), "home-cw-title")->text == "Continue Watching");
    CHECK(ui::findElement(screen.root(), "home-ra-title")->text == "Recently Added");
    CHECK(ui::findElement(screen.root(), "home-cw-0")->text == "Title 0");
    CHECK(ui::findElement(screen.root(), "home-cw-0-subtitle")->text == "S1 E1");

    // 1920x1080 safe area: hero row, then one thumb rail and one poster rail,
    // both sized from the P0-3 theme tokens.
    CHECK(ui::findElement(screen.root(), "home-hero-row")->rect == ui::Rect{88, 32, 1744, 300});
    CHECK(ui::findElement(screen.root(), ui::HomeScreen::kAddCardId)->rect ==
          ui::Rect{1392, 32, 208, 300});
    CHECK(ui::findElement(screen.root(), ui::HomeScreen::kSourcesCardId)->rect ==
          ui::Rect{1624, 32, 208, 300});
    CHECK(ui::findElement(screen.root(), "home-cw-0")->rect == ui::Rect{88, 396, 360, 200});
    CHECK(ui::findElement(screen.root(), "home-cw-1")->rect == ui::Rect{488, 396, 360, 200});
    CHECK(ui::findElement(screen.root(), "home-ra-0")->rect == ui::Rect{88, 660, 176, 264});
    CHECK(ui::findElement(screen.root(), "home-ra-1")->rect == ui::Rect{304, 660, 176, 264});

    // Left clamps at the rail start; Right stops at its end.
    CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-0");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-1");
    CHECK(ui::findElement(screen.root(), "home-hero-title")->text == "Title 1");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-2");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-2");
    checkFocus(screen);

    // Down crosses to Recently Added at the same position, clamped there.
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ra-1");
    checkFocus(screen);
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None); // bottom rail clamps
    CHECK(screen.focusedId() == "home-ra-1");
    CHECK(press(screen, RemoteKey::Up).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-1");

    // Up reaches the action card; Down returns to the first rail.
    CHECK(press(screen, RemoteKey::Up).kind == Kind::None);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);
    CHECK(press(screen, RemoteKey::Up).kind == Kind::None); // top clamps
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-0");
    checkFocus(screen);
}

TEST_CASE("m3 home screen cold launch focuses Add Source and hides empty rails") {
    HomeScreen screen(HomeModel{}, kNow);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);

    // No fake card and no empty rail.
    CHECK_FALSE(inTree(screen, "home-cw-rail"));
    CHECK_FALSE(inTree(screen, "home-ra-rail"));
    CHECK_FALSE(inTree(screen, "home-cw-0"));
    CHECK_FALSE(inTree(screen, "home-ra-0"));
    CHECK(ui::findElement(screen.root(), "home-hero-title")->text == "Your library");
    CHECK(ui::findElement(screen.root(), "home-hero-subtitle")->text.find("Add a source") !=
          std::string::npos);

    // Up/Down/Left clamp on the add card; Right reaches the Sources card.
    for (RemoteKey key : {RemoteKey::Up, RemoteKey::Down, RemoteKey::Left}) {
        CHECK(press(screen, key).kind == Kind::None);
        CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
        checkFocus(screen);
    }
    const HomeScreen::Result add = press(screen, RemoteKey::Enter);
    CHECK(add.kind == Kind::AddSource);
    CHECK(add.id.empty());
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == ui::HomeScreen::kSourcesCardId);
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None); // right edge clamps
    CHECK(screen.focusedId() == ui::HomeScreen::kSourcesCardId);
    const HomeScreen::Result sources = press(screen, RemoteKey::Enter);
    CHECK(sources.kind == Kind::Sources);
    CHECK(sources.id.empty());
    CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(press(screen, RemoteKey::Back).kind == Kind::Back);
}

TEST_CASE("m3 home screen hides only the empty rail") {
    HomeModel model;
    model.recentlyAdded = cards("ra-", 2);
    HomeScreen screen(model, kNow);

    CHECK_FALSE(inTree(screen, "home-cw-rail"));
    CHECK(inTree(screen, "home-ra-rail"));
    CHECK(screen.focusedId() == "home-ra-0");
    checkFocus(screen);

    // With no Continue Watching rail the next stop above Recently Added is the
    // action card, and Down comes back to it.
    CHECK(press(screen, RemoteKey::Up).kind == Kind::None);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ra-0");
}

TEST_CASE("m3 home screen draws no bar for unknown progress") {
    HomeModel model;
    model.continueWatching = {
        card("half", "Half", "45 min", 0.5f),
        card("unknown", "Unknown", "45 min"),
        card("zero", "Zero", "45 min", 0.0f),
    };
    HomeScreen screen(model, kNow);

    const ui::Element* half = ui::findElement(screen.root(), "home-cw-0-progress");
    REQUIRE(half != nullptr);
    REQUIRE(half->style.width.px.has_value());
    CHECK(*half->style.width.px == 100); // half of the legacy 200 px progress basis
    REQUIRE(half->style.height.px.has_value());
    CHECK(*half->style.height.px == ui::theme::kHomeProgressHeight);
    CHECK(half->rect.h == ui::theme::kHomeProgressHeight);
    // The bar sits inside the card's bottom inset.
    const ui::Element* thumb = ui::findElement(screen.root(), "home-cw-0");
    CHECK(half->rect.x == thumb->rect.x + 10);
    CHECK(half->rect.y + half->rect.h == thumb->rect.y + thumb->rect.h - 8);
    // The bar reaches the screen through the existing paint path.
    const auto paint = ui::buildPaintCommands(screen.root());
    CHECK(std::any_of(paint.begin(), paint.end(), [&](const ui::PaintCommand& command) {
        return command.rect == half->rect;
    }));

    // Unknown progress has no bar element at all, never a 0% bar.
    CHECK(ui::findElement(screen.root(), "home-cw-1-progress") == nullptr);
    // A known zero is a real bar with nothing filled.
    const ui::Element* zero = ui::findElement(screen.root(), "home-cw-2-progress");
    REQUIRE(zero != nullptr);
    REQUIRE(zero->style.width.px.has_value());
    CHECK(*zero->style.width.px == 0);
}

TEST_CASE("m3 home screen keeps a long rail to its window and reaches every card") {
    const int count = 60;
    HomeModel model;
    model.continueWatching = cards("cw-", count);
    HomeScreen screen(model, kNow);
    const int visible = ui::HomeScreen::visibleCards(0);
    CHECK(visible == 4); // four 360 px thumbs at 40 px gap fit the 1744 px content width

    for (int i = 0; i < count; ++i)
        CHECK(inTree(screen, "home-cw-" + std::to_string(i)) == (i < visible));
    checkFocus(screen);

    // Right walks the whole rail; the window follows focus card by card.
    for (int i = 1; i < count; ++i) {
        CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
        CHECK(screen.focusedId() == "home-cw-" + std::to_string(i));
        const int start = std::clamp(i - visible + 1, 0, count - visible);
        CHECK(inTree(screen, "home-cw-" + std::to_string(start)));
        CHECK(inTree(screen, "home-cw-" + std::to_string(start + visible - 1)));
        if (start > 0) CHECK_FALSE(inTree(screen, "home-cw-" + std::to_string(start - 1)));
        if (start + visible < count)
            CHECK_FALSE(inTree(screen, "home-cw-" + std::to_string(start + visible)));
        checkFocus(screen);
    }
    CHECK(screen.focusedId() == "home-cw-59");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None); // end clamps, no wrap
    CHECK(screen.focusedId() == "home-cw-59");

    // Left walks back to the first card.
    for (int i = count - 2; i >= 0; --i) {
        CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
        CHECK(screen.focusedId() == "home-cw-" + std::to_string(i));
    }
    for (int i = 0; i < count; ++i)
        CHECK(inTree(screen, "home-cw-" + std::to_string(i)) == (i < visible));
}

TEST_CASE("m3 home screen opens exactly the activated card") {
    HomeModel model;
    model.continueWatching = {card("content-42", "Movie", "2h 18m", 0.25f, "4K")};
    model.recentlyAdded = {card("content-7", "Other", "S2 E4")};
    HomeScreen screen(model, kNow);
    CHECK(ui::findElement(screen.root(), "home-cw-0-badge")->text == "4K");

    const HomeScreen::Result open = press(screen, RemoteKey::Enter);
    CHECK(open.kind == Kind::Open);
    CHECK(open.id == "content-42");

    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    const HomeScreen::Result other = press(screen, RemoteKey::Enter);
    CHECK(other.kind == Kind::Open);
    CHECK(other.id == "content-7");

    // An entry with no identity reports nothing rather than a fake open.
    HomeModel anonymous;
    anonymous.continueWatching = {card("", "Anonymous", "")};
    HomeScreen unnamed(anonymous, kNow);
    CHECK_FALSE(inTree(unnamed, "home-cw-0-subtitle")); // no subtitle, no empty label
    const HomeScreen::Result none = press(unnamed, RemoteKey::Enter);
    CHECK(none.kind == Kind::None);
    CHECK(none.id.empty());
}

TEST_CASE("m3 home screen rebuilds around the focused card instead of resetting it") {
    HomeModel model;
    model.continueWatching = cards("cw-", 3);
    model.recentlyAdded = cards("ra-", 2);
    HomeScreen screen(model, kNow);
    REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
    REQUIRE(screen.focusedId() == "home-cw-1");

    // The library changed while the viewer was away: the same rail and the
    // same card keep focus, and the window does not jump back to the start.
    model.continueWatching = cards("cw-", 4);
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-1");
    checkFocus(screen);

    // A card that disappeared falls back to a real element, never a stale id.
    model.continueWatching = cards("cw-", 1);
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);
}

TEST_CASE("m3 home screen publishes only the rails it draws") {
    HomeModel model;
    model.continueWatching = cards("cw-", 2);
    model.recentlyAdded = cards("ra-", 2);
    HomeScreen screen(model, kNow);
    // Two data-backed rails only: no ranking source exists, so no "Top 10"
    // rail is synthesised from the insertion order.
    CHECK(screen.visibleRailIds() ==
          std::vector<std::string>{"home-cw-rail", "home-ra-rail"});
    CHECK_FALSE(inTree(screen, "home-ranked-rail"));
    CHECK_FALSE(inTree(screen, "home-ranked-0"));

    HomeModel empty;
    HomeScreen cold(empty, kNow);
    CHECK(cold.visibleRailIds().empty());
    CHECK_FALSE(inTree(cold, "home-cw-rail"));
    CHECK_FALSE(inTree(cold, "home-ra-rail"));
    // The honest empty state and the add entry are both on screen.
    CHECK(ui::findElement(cold.root(), "home-hero-subtitle")->text.find("Add a source") !=
          std::string::npos);
    CHECK(inTree(cold, std::string(ui::HomeScreen::kAddCardId)));
}

TEST_CASE("p0-3 home geometry comes from the theme tokens") {
    CHECK(ui::theme::kHomePosterWidth == 176);
    CHECK(ui::theme::kHomePosterHeight == 264);
    CHECK(ui::theme::kHomeThumbWidth == 360);
    CHECK(ui::theme::kHomeThumbHeight == 200);
    CHECK(ui::theme::kHomeCardGap == 40);
    CHECK(ui::theme::kHomeCaptionTitleSize == 24);
    CHECK(ui::theme::kHomeCaptionSubtitleSize == 20);
    CHECK(ui::theme::kHomeProgressHeight == 4);
    CHECK(ui::theme::kRowBandStartFraction == doctest::Approx(0.50f));
    CHECK(ui::theme::kRowBandStartY == ui::theme::kCanvasHeight / 2);
    CHECK(ui::theme::kRowBandStartY == 540);
    CHECK(ui::theme::kFocusScale == doctest::Approx(1.05f));

    HomeModel model;
    model.continueWatching = cards("cw-", 3);
    model.recentlyAdded = cards("ra-", 2);
    HomeScreen screen(model, kNow);

    const ui::Element* thumb = ui::findElement(screen.root(), "home-cw-0");
    REQUIRE(thumb != nullptr);
    CHECK(thumb->rect.w == ui::theme::kHomeThumbWidth);
    CHECK(thumb->rect.h == ui::theme::kHomeThumbHeight);
    const ui::Element* poster = ui::findElement(screen.root(), "home-ra-0");
    REQUIRE(poster != nullptr);
    CHECK(poster->rect.w == ui::theme::kHomePosterWidth);
    CHECK(poster->rect.h == ui::theme::kHomePosterHeight);
    CHECK(ui::findElement(screen.root(), "home-cw-1")->rect.x - (thumb->rect.x + thumb->rect.w) ==
          ui::theme::kHomeCardGap);
    CHECK(ui::findElement(screen.root(), "home-ra-1")->rect.x -
              (poster->rect.x + poster->rect.w) ==
          ui::theme::kHomeCardGap);
    CHECK(poster->rect.y >= ui::theme::kRowBandStartY); // poster rail sits in the lower band
    CHECK(ui::findElement(screen.root(), "home-cw-1-subtitle")->rect.h ==
          ui::theme::kHomeCaptionSubtitleSize);
    CHECK(ui::HomeScreen::visibleCards(0) == 4);
    CHECK(ui::HomeScreen::visibleCards(1) == 8);
}

TEST_CASE("p0-3 home card focus scale settles at the theme token") {
    HomeModel model;
    model.continueWatching = cards("cw-", 3);
    HomeScreen screen(model, kNow);

    // Neutral at rest, then eased to the token scale over the 120 ms animation.
    CHECK(screen.pose("home-cw-0", kNow).scale == doctest::Approx(1.0f));
    REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
    REQUIRE(screen.focusedId() == "home-cw-1");
    const FrameTime settled = kNow + std::chrono::milliseconds(200);
    CHECK(screen.pose("home-cw-1", settled).scale == doctest::Approx(ui::theme::kFocusScale));
    CHECK(screen.pose("home-cw-1", settled).liftPx > 0.0f); // focus is not colour-only
    CHECK(screen.pose("home-cw-0", settled).scale == doctest::Approx(1.0f));
}

TEST_CASE("p0-3 home keeps every element id and the focus order") {
    HomeModel model;
    model.continueWatching = {card("cw", "Thumb", "S1 E1", 0.5f, "4K"),
                              card("cw2", "Thumb 2", "S1 E2")};
    model.recentlyAdded = {card("ra", "Poster", "2024", 0.25f, "HD")};
    HomeScreen screen(model, kNow);

    CHECK(ui::validateElementIds(screen.root()));
    for (const char* id : {"home-root", "home-hero", "home-hero-row", "home-hero-title",
                           "home-hero-subtitle", "home-add", "home-sources", "home-cw-rail",
                           "home-cw-title", "home-cw-cards", "home-cw-0", "home-cw-0-subtitle",
                           "home-cw-0-badge", "home-cw-0-progress", "home-cw-1", "home-ra-rail",
                           "home-ra-title", "home-ra-cards", "home-ra-0", "home-ra-0-subtitle",
                           "home-ra-0-badge", "home-ra-0-progress"}) {
        INFO(id);
        CHECK(inTree(screen, id));
    }
    // Landing order is unchanged: action cards first, then CW, then RA.
    const std::vector<std::string> expected{"home-add", "home-sources", "home-cw-0", "home-cw-1",
                                             "home-ra-0"};
    CHECK(screen.graph().landingOrder == expected);
}

