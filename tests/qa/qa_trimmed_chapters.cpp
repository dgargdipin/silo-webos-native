#include <doctest.h>

#include "ui/player_hud.hpp"

/// Play an edit that ends at 90 seconds but retains the original chapter
/// table. Press Next at 75 seconds. The removed credits have no picture.
TEST_CASE("QA Next cannot jump to a chapter cut out of the movie") {
    constexpr int64_t second = 1'000'000'000;
    const auto chapters = player::loadChapters({
        {1, 1000, 0, 60'000, "Opening"},
        {1, 1000, 60'000, 120'000, "Finale"},
        {1, 1000, 120'000, 180'000, "Credits"},
    });
    const auto duration = 90 * second;
    const auto position = 75 * second;
    player::ChapterNavigation navigation(chapters, duration);
    REQUIRE(navigation.currentIndex(position) == 1);
    ui::PlayerHudModel model;
    model.chapters = navigation;
    model.durationNs = duration;
    model.positionNs = 50 * second;
    ui::PlayerHud hud(model, {});
    REQUIRE(hud.focusedId() == "player-hud-play");
    for (int step = 0; step < 3; ++step) hud.handleKey(ui::RemoteKey::Right, {});
    REQUIRE(hud.focusedId() == "player-hud-chapter-next");
    REQUIRE(navigation.jumpTarget(navigation.nextIndex(*model.positionNs)) == 60 * second);
    CHECK(hud.handleKey(ui::RemoteKey::Enter, {}).kind == ui::PlayerHud::Result::Kind::NextChapter);

    model.positionNs = position;
    hud.update(model, {});
    CHECK(navigation.nextIndex(position) == -1);
    CHECK(hud.focusedId() != "player-hud-chapter-next");
    CHECK(ui::findElement(hud.root(), "player-hud-chapter-next") == nullptr);
    CHECK(ui::findElement(hud.root(), "player-hud-next-chapter") == nullptr);
}
