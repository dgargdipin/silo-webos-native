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
using ui::HomeRow;
using ui::HomeRowKind;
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

    // The focus marquee follows the focused card but is never focusable.
    const ui::Element* marquee = ui::findElement(screen.root(), "home-marquee");
    REQUIRE(marquee != nullptr);
    CHECK_FALSE(marquee->focusable);
    REQUIRE(ui::findElement(screen.root(), "home-marquee-tick") != nullptr);
    CHECK(ui::findElement(screen.root(), "home-marquee-eyebrow")->text == "CONTINUE WATCHING");
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "Title 0");
    CHECK(ui::findElement(screen.root(), "home-marquee-meta")->text.find("S1 E1") !=
          std::string::npos);
    CHECK(std::find(screen.graph().landingOrder.begin(), screen.graph().landingOrder.end(),
                    "home-marquee") == screen.graph().landingOrder.end());
    CHECK(ui::findElement(screen.root(), "home-cw-title")->text == "Continue Watching");
    CHECK(ui::findElement(screen.root(), "home-ra-title")->text == "Recently Added");
    CHECK(ui::findElement(screen.root(), "home-cw-0")->text == "Title 0");
    CHECK(ui::findElement(screen.root(), "home-cw-0-subtitle")->text == "S1 E1");

    // Focused 360x200 thumb rail card at the top of the lower row band.
    CHECK(ui::findElement(screen.root(), "home-cw-0")->rect ==
          ui::Rect{88, 652, 360, 200});
    CHECK(ui::findElement(screen.root(), "home-cw-1")->rect ==
          ui::Rect{488, 652, 360, 200});

    // Left clamps at the rail start; Right stops at its end.
    CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-0");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-1");
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "Title 1");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-2");
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-2");
    checkFocus(screen);

    // Down crosses to Recently Added, remembering the focused card; the
    // poster card is materialized inside the viewport at the band top.
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ra-1");
    checkFocus(screen);
    CHECK(ui::findElement(screen.root(), "home-ra-1")->rect ==
          ui::Rect{380, 596, 252, 378});
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None); // bottom rail clamps
    CHECK(screen.focusedId() == "home-ra-1");
    CHECK(press(screen, RemoteKey::Up).kind == Kind::None);
    CHECK(screen.focusedId() == "home-cw-2"); // remembered item in CW

    // Up from the first shelf enters the top bar (owned by ShellRuntime).
    CHECK(press(screen, RemoteKey::Up).kind == Kind::TopBar);
    checkFocus(screen);
}

TEST_CASE("m3 home screen cold launch focuses Add Source and hides empty rails") {
    HomeScreen screen(HomeModel{}, kNow);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);

    // No fake card and no empty rail; no invented marquee title.
    CHECK_FALSE(inTree(screen, "home-cw-rail"));
    CHECK_FALSE(inTree(screen, "home-ra-rail"));
    CHECK_FALSE(inTree(screen, "home-cw-0"));
    CHECK_FALSE(inTree(screen, "home-ra-0"));
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text.empty());
    CHECK(ui::findElement(screen.root(), "home-marquee-eyebrow")->text.empty());
    CHECK(ui::findElement(screen.root(), "home-marquee-synopsis")->text.find("Add a source") !=
          std::string::npos);

    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);
    const HomeScreen::Result add = press(screen, RemoteKey::Enter);
    CHECK(add.kind == Kind::AddSource);
    CHECK(add.id.empty());
    CHECK(press(screen, RemoteKey::Up).kind == Kind::TopBar);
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

    CHECK(press(screen, RemoteKey::Up).kind == Kind::TopBar);
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None); // bottom clamps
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
    // 50% of the thumb's usable width: 360 - 2 * 10 = 340 -> 170 px.
    CHECK(*half->style.width.px == 170);
    REQUIRE(half->style.height.px.has_value());
    CHECK(*half->style.height.px == ui::theme::kHomeProgressHeight);
    CHECK(half->rect.h == ui::theme::kHomeProgressHeight);
    // The bar sits inside the 360 px thumb slot with 10/8 px insets.
    const ui::Element* thumb = ui::findElement(screen.root(), "home-cw-0");
    CHECK(half->rect.x == thumb->rect.x + 10);
    CHECK(half->rect.w == 170);
    CHECK(half->rect.y + half->rect.h == thumb->rect.y + thumb->rect.h - 8);
    const auto paint = ui::buildPaintCommands(screen.root());
    CHECK(std::any_of(paint.begin(), paint.end(), [&](const ui::PaintCommand& command) {
        return command.rect == half->rect;
    }));

    CHECK(ui::findElement(screen.root(), "home-cw-1-progress") == nullptr);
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

    for (int i = count - 2; i >= 0; --i) {
        CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
        CHECK(screen.focusedId() == "home-cw-" + std::to_string(i));
        checkFocus(screen);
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

    model.continueWatching = cards("cw-", 4);
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-1");
    checkFocus(screen);

    // A removed card falls back to its nearest surviving neighbour in the same
    // shelf (never a stale id, never a phantom open).
    model.continueWatching = cards("cw-", 1);
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-0");
    checkFocus(screen);
}

TEST_CASE("m3 home screen publishes only the rails it draws") {
    HomeModel model;
    model.continueWatching = cards("cw-", 2);
    model.recentlyAdded = cards("ra-", 2);
    HomeScreen screen(model, kNow);
    CHECK(screen.visibleRailIds() ==
          std::vector<std::string>{"home-cw-rail", "home-ra-rail"});
    CHECK_FALSE(inTree(screen, "home-ranked-rail"));
    CHECK_FALSE(inTree(screen, "home-ranked-0"));

    HomeModel empty;
    HomeScreen cold(empty, kNow);
    CHECK(cold.visibleRailIds().empty());
    CHECK_FALSE(inTree(cold, "home-cw-rail"));
    CHECK_FALSE(inTree(cold, "home-ra-rail"));
    CHECK(ui::findElement(cold.root(), "home-marquee-synopsis")->text.find("Add a source") !=
          std::string::npos);
    CHECK(inTree(cold, std::string(ui::HomeScreen::kAddCardId)));
}

TEST_CASE("p0-3 home geometry comes from the theme tokens") {
    CHECK(ui::theme::kHomePosterWidth == 252);
    CHECK(ui::theme::kHomePosterHeight == 378);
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
    CHECK(thumb->rect.y >= ui::theme::kRowBandStartY);
    CHECK(ui::findElement(screen.root(), "home-cw-1")->rect.x - (thumb->rect.x + thumb->rect.w) ==
          ui::theme::kHomeCardGap);
    CHECK(ui::findElement(screen.root(), "home-cw-1-subtitle")->rect.h ==
          ui::theme::kHomeCaptionSubtitleSize);
    CHECK(ui::HomeScreen::visibleCards(0) == 4);
    CHECK(ui::HomeScreen::visibleCards(1) == 6);

    REQUIRE(press(screen, RemoteKey::Down).kind == Kind::None);
    const ui::Element* poster = ui::findElement(screen.root(), "home-ra-0");
    REQUIRE(poster != nullptr);
    CHECK(poster->rect.w == ui::theme::kHomePosterWidth);
    CHECK(poster->rect.h == ui::theme::kHomePosterHeight);
    CHECK(poster->rect.y >= ui::theme::kRowBandStartY);
    CHECK(poster->rect.y + poster->rect.h <= 1080);
    CHECK(ui::findElement(screen.root(), "home-ra-1")->rect.x -
              (poster->rect.x + poster->rect.w) ==
          ui::theme::kHomeCardGap);
}

TEST_CASE("p0-3 home card focus scale settles at the theme token") {
    HomeModel model;
    model.continueWatching = cards("cw-", 3);
    HomeScreen screen(model, kNow);

    CHECK(screen.pose("home-cw-0", kNow).scale == doctest::Approx(1.0f));
    REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
    REQUIRE(screen.focusedId() == "home-cw-1");
    const FrameTime settled = kNow + std::chrono::milliseconds(200);
    CHECK(screen.pose("home-cw-1", settled).scale == doctest::Approx(ui::theme::kFocusScale));
    CHECK(screen.pose("home-cw-1", settled).liftPx > 0.0f);
    CHECK(screen.pose("home-cw-0", settled).scale == doctest::Approx(1.0f));
}

TEST_CASE("p0-3 home keeps every element id and the focus order") {
    HomeModel model;
    model.continueWatching = {card("cw", "Thumb", "S1 E1", 0.5f, "4K"),
                              card("cw2", "Thumb 2", "S1 E2")};
    model.recentlyAdded = {card("ra", "Poster", "2024", 0.25f, "HD")};
    HomeScreen screen(model, kNow);

    CHECK(ui::validateElementIds(screen.root()));
    for (const char* id : {"home-root", "topbar-slot", "home-marquee", "home-marquee-tick",
                           "home-marquee-eyebrow", "home-marquee-title", "home-marquee-meta",
                           "home-marquee-synopsis", "home-cw-rail", "home-cw-title",
                           "home-cw-cards", "home-cw-0", "home-cw-0-title",
                           "home-cw-0-subtitle", "home-cw-0-badge", "home-cw-0-progress",
                           "home-cw-1", "home-ra-rail", "home-ra-title"}) {
        INFO(id);
        CHECK(inTree(screen, id));
    }
    // The marquee is passive; landing order names only presented cards.
    const std::vector<std::string> expected{"home-cw-0", "home-cw-1"};
    CHECK(screen.graph().landingOrder == expected);
    CHECK(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ra-0");
    CHECK(inTree(screen, "home-ra-0"));
    CHECK(inTree(screen, "home-ra-0-subtitle"));
    CHECK(inTree(screen, "home-ra-0-badge"));
    CHECK(inTree(screen, "home-ra-0-progress"));
    CHECK(ui::validateElementIds(screen.root()));
}

TEST_CASE("p0-2 marquee follows focus, is passive and shows an honest empty state") {
    HomeModel model;
    HomeCard first = card("first", "First Film", "", 0.25f);
    first.overview = "A quiet first synopsis.";
    first.year = 2021;
    first.contentType = "movie";
    first.runtimeMinutes = 104;
    HomeCard second = card("second", "Second Film", "");
    second.overview = "Second synopsis.";
    model.continueWatching = {first, second};
    HomeScreen screen(model, kNow);
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "First Film");
    CHECK(ui::findElement(screen.root(), "home-marquee-synopsis")->text ==
          "A quiet first synopsis.");
    CHECK(ui::findElement(screen.root(), "home-marquee-meta")->text.find("2021") !=
          std::string::npos);
    for (const char* id : {"home-marquee", "home-marquee-tick", "home-marquee-eyebrow",
                           "home-marquee-title", "home-marquee-meta", "home-marquee-synopsis"}) {
        const ui::Element* e = ui::findElement(screen.root(), id);
        REQUIRE(e != nullptr);
        CHECK_FALSE(e->focusable);
        CHECK(std::find(screen.graph().landingOrder.begin(), screen.graph().landingOrder.end(),
                        id) == screen.graph().landingOrder.end());
    }
    REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "Second Film");
    CHECK(ui::findElement(screen.root(), "home-marquee-synopsis")->text == "Second synopsis.");
    // Removing the previewed card reconciles to the surviving card.
    model.continueWatching = {second};
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-0");
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "Second Film");
}

TEST_CASE("p0-3 continue watching captions are honest time-left, percent or omitted") {
    HomeModel model;
    HomeCard timed = card("timed", "Timed", "");
    timed.positionSeconds = 1380; // 23:00
    timed.durationSeconds = 2760; // 46:00 -> 23 minutes left
    timed.progressFraction = 0.5f;
    HomeCard percentOnly = card("percent", "Percent", "", 0.5f);
    HomeCard unknown = card("unknown", "Unknown", "");
    HomeCard explicitCaption = card("explicit", "Explicit", "S01E02");
    model.continueWatching = {timed, percentOnly, unknown, explicitCaption};
    HomeScreen screen(model, kNow);
    CHECK(ui::findElement(screen.root(), "home-cw-0-subtitle")->text == "23m left");
    CHECK(ui::findElement(screen.root(), "home-cw-1-subtitle")->text == "50% watched");
    CHECK_FALSE(inTree(screen, "home-cw-2-subtitle"));
    CHECK(ui::findElement(screen.root(), "home-cw-3-subtitle")->text == "S01E02");
    CHECK(ui::findElement(screen.root(), "home-marquee-meta")->text.find("Resume") !=
          std::string::npos);
    CHECK(ui::findElement(screen.root(), "home-marquee-meta")->text.find("23m left") !=
          std::string::npos);
}

TEST_CASE("p0-3 home handles 0/1/7/8/12/20/100 card fixtures inside the viewport") {
    for (int count : {0, 1, 7, 8, 12, 20, 100}) {
        CAPTURE(count);
        HomeModel model;
        if (count > 0) model.continueWatching = cards("cw-", count);
        HomeScreen screen(model, kNow);
        checkFocus(screen);
        if (count == 0) {
            CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
            continue;
        }
        const int visible = ui::HomeScreen::visibleCards(0);
        int presented = 0;
        for (int i = 0; i < count; ++i) {
            CHECK(screen.focusedId() == "home-cw-" + std::to_string(i));
            checkFocus(screen);
            presented = 0;
            for (int j = 0; j < count; ++j)
                if (inTree(screen, "home-cw-" + std::to_string(j))) ++presented;
            CHECK(presented <= visible);
            CHECK(inTree(screen, screen.focusedId()));
            if (i + 1 < count) REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
        }
        CHECK(screen.focusedId() == "home-cw-" + std::to_string(count - 1));
    }
}

TEST_CASE("p0-3 home keeps focus by card identity across reorder and removal") {
    auto make = [](std::string id, std::string title) {
        return card(std::move(id), std::move(title), "");
    };
    HomeModel model;
    model.continueWatching = {make("a", "Alpha"), make("b", "Beta"), make("c", "Gamma")};
    HomeScreen screen(model, kNow);
    REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
    REQUIRE(screen.focusedId() == "home-cw-1");
    CHECK(press(screen, RemoteKey::Enter).id == "b");

    // Reorder: the same card b moves to index 0; focus follows its identity.
    model.continueWatching = {make("b", "Beta"), make("c", "Gamma"), make("a", "Alpha")};
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-0");
    CHECK(press(screen, RemoteKey::Enter).id == "b");
    checkFocus(screen);

    // Removal: b gone -> nearest surviving neighbour in the prior order (c).
    model.continueWatching = {make("c", "Gamma"), make("a", "Alpha")};
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "home-cw-0");
    CHECK(press(screen, RemoteKey::Enter).id == "c");
    checkFocus(screen);

    // Whole shelf gone -> next nonempty shelf (or add when nothing remains).
    HomeModel withRa;
    withRa.recentlyAdded = {make("ra1", "Poster")};
    screen.refresh(withRa, kNow);
    CHECK(screen.focusedId() == "home-ra-0");
    screen.refresh(HomeModel{}, kNow);
    CHECK(screen.focusedId() == ui::HomeScreen::kAddCardId);
    checkFocus(screen);
}

TEST_CASE("p0-4 ether sections preserve identities, order, cap 20 and dedupe within row") {
    HomeModel model;
    model.continueWatching = cards("cw-", 1);
    HomeRow movies;
    movies.kind = HomeRowKind::Ether;
    movies.sectionId = "movies";
    movies.title = "Movies";
    for (int i = 0; i < 25; ++i)
        movies.cards.push_back(card("m" + std::to_string(i), "Movie " + std::to_string(i), ""));
    movies.cards.push_back(card("m0", "Duplicate Movie 0", ""));
    HomeRow shows;
    shows.kind = HomeRowKind::Ether;
    shows.sectionId = "shows";
    shows.title = "Shows";
    shows.cards = {card("s0", "Show 0", ""), card("s1", "Show 1", "")};
    model.etherSections = {movies, shows};
    model.etherStatus = "Ether: loaded(2)";

    HomeScreen screen(model, kNow);
    CHECK(screen.visibleRailIds() ==
          std::vector<std::string>{"home-cw-rail", "home-ether-rail-movies",
                                   "home-ether-rail-shows"});
    CHECK(ui::findElement(screen.root(), "home-ether-status")->text == "Ether: loaded(2)");
    // Local rows lead; Down walks the Ether shelf next.
    REQUIRE(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ether-0-0");
    CHECK(inTree(screen, "home-ether-rail-movies"));
    CHECK(ui::findElement(screen.root(), "home-ether-title-movies")->text == "Movies");
    CHECK(ui::findElement(screen.root(), "home-ether-0-0")->text == "Movie 0");
    CHECK(ui::findElement(screen.root(), "home-marquee-eyebrow")->text == "MOVIES");
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text == "Movie 0");

    // Cap at 20 cards: index 19 is last and no 20th card exists, duplicate
    // m0 was dropped within the row (not re-ranked or merged across rows).
    for (int i = 1; i < 20; ++i) {
        REQUIRE(press(screen, RemoteKey::Right).kind == Kind::None);
        CHECK(screen.focusedId() == "home-ether-0-" + std::to_string(i));
        checkFocus(screen);
    }
    CHECK(press(screen, RemoteKey::Right).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ether-0-19");
    CHECK_FALSE(inTree(screen, "home-ether-0-20"));
    CHECK(press(screen, RemoteKey::Left).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ether-0-18");

    // Down moves to the next Ether row at the nearest card (clamped to that
    // row's length; the row remembered position is used when present).
    REQUIRE(press(screen, RemoteKey::Down).kind == Kind::None);
    CHECK(screen.focusedId() == "home-ether-1-1");
    CHECK(ui::findElement(screen.root(), "home-ether-title-shows")->text == "Shows");
    CHECK(ui::findElement(screen.root(), "home-ether-1-1")->text == "Show 1");
    CHECK(ui::validateElementIds(screen.root()));
}

TEST_CASE("p0-2 empty Home marquee has no invented title and a single action") {
    HomeScreen screen(HomeModel{}, kNow);
    CHECK(ui::findElement(screen.root(), "home-marquee-title")->text.empty());
    CHECK(ui::findElement(screen.root(), "home-marquee-eyebrow")->text.empty());
    CHECK(ui::findElement(screen.root(), "home-marquee-meta")->text.empty());
    CHECK(ui::findElement(screen.root(), "home-marquee-synopsis")->text ==
          "No titles yet. Add a source to get started.");
    CHECK(ui::findElement(screen.root(), "home-add") != nullptr);
    CHECK(ui::findElement(screen.root(), "home-hero") == nullptr);
    CHECK(ui::findElement(screen.root(), "home-sources") == nullptr);
    CHECK(ui::validateElementIds(screen.root()));
}

TEST_CASE("Living room: all six portrait slots stay navigable through a full shelf") {
    HomeModel model;
    model.recentlyAdded = cards("title-", 15);
    HomeScreen screen(model, kNow);
    for (int i = 0; i < 15; ++i) {
        checkFocus(screen);
        REQUIRE(screen.focusedId() == "home-ra-" + std::to_string(i));
        const auto* tile = ui::findElement(screen.root(), screen.focusedId());
        REQUIRE(tile);
        CHECK(tile->rect.w * 3 == tile->rect.h * 2);
        CHECK(tile->rect.y + tile->rect.h + 64 <= ui::theme::kCanvasHeight);
        press(screen, RemoteKey::Right);
    }
    for (int i = 0; i < 14; ++i) press(screen, RemoteKey::Left);
    CHECK(screen.focusedId() == "home-ra-0");
    checkFocus(screen);
}

TEST_CASE("home screen renders marquee rating chips and builds prioritized prefetch targets") {
    HomeModel model;
    model.etherStatus = "Connected";

    HomeRow shelf0;
    shelf0.kind = HomeRowKind::Ether;
    shelf0.sectionId = "recently-added";
    shelf0.title = "Recently Added";
    for (int i = 0; i < 12; ++i) {
        HomeCard c;
        c.id = "m-" + std::to_string(i);
        c.title = "Movie " + std::to_string(i);
        c.year = 2024;
        c.posterUrl = "/art/poster-" + std::to_string(i);
        c.backdropUrl = "/art/hero-" + std::to_string(i);
        if (i == 0) {
            c.ratings = {
                {"imdb", "IMDb 8.6", 86},
                {"rt_critic", "RT 96%", 96},
                {"mal", "MAL 8.8", 88},
                {"tmdb", "TMDB 8.5", 85},
            };
        }
        shelf0.cards.push_back(std::move(c));
    }

    HomeRow shelf1;
    shelf1.kind = HomeRowKind::Ether;
    shelf1.sectionId = "anime";
    shelf1.title = "Anime";
    for (int i = 0; i < 5; ++i) {
        HomeCard c;
        c.id = "a-" + std::to_string(i);
        c.title = "Anime " + std::to_string(i);
        c.posterUrl = "/art/anime-poster-" + std::to_string(i);
        c.backdropUrl = "/art/anime-hero-" + std::to_string(i);
        shelf1.cards.push_back(std::move(c));
    }

    model.etherSections.push_back(std::move(shelf0));
    model.etherSections.push_back(std::move(shelf1));

    HomeScreen screen(model, kNow);
    const auto* r0 = ui::findElement(screen.root(), "home-marquee-rating-0");
    const auto* r1 = ui::findElement(screen.root(), "home-marquee-rating-1");
    const auto* r2 = ui::findElement(screen.root(), "home-marquee-rating-2");
    const auto* r3 = ui::findElement(screen.root(), "home-marquee-rating-3");
    REQUIRE(r0 != nullptr);
    REQUIRE(r1 != nullptr);
    REQUIRE(r2 != nullptr);
    CHECK(r3 == nullptr);  // capped at 3 chips on the marquee
    CHECK(r0->text == "IMDb 8.6");
    CHECK(r1->text == "RT 96%");
    CHECK(r2->text == "MAL 8.8");

    const auto targets = screen.prefetchTargets();
    REQUIRE(!targets.empty());
    bool sawNextHero = false;
    bool sawOffscreenPoster = false;
    bool sawNextRowHero = false;
    bool sawNextRowPoster = false;
    for (const auto& t : targets) {
        if (t.url == "/art/hero-1" && t.hero) sawNextHero = true;
        if (t.url == "/art/poster-7" && !t.hero) sawOffscreenPoster = true;
        if (t.url == "/art/anime-hero-0" && t.hero) sawNextRowHero = true;
        if (t.url == "/art/anime-poster-2" && !t.hero) sawNextRowPoster = true;
    }
    CHECK(sawNextHero);
    CHECK(sawOffscreenPoster);
    CHECK(sawNextRowHero);
    CHECK(sawNextRowPoster);
}
