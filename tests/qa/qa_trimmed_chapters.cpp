#include <doctest.h>

#include <utility>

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
    model.positionNs = position;
    ui::PlayerHud hud(std::move(model), {});
    REQUIRE(hud.focusedId() == "player-hud-play");
    for (int step = 0; step < 3; ++step) hud.handleKey(ui::RemoteKey::Right, {});
    REQUIRE(hud.focusedId() == "player-hud-chapter-next");
    const auto result = hud.handleKey(ui::RemoteKey::Enter, {});
    const int next = navigation.nextIndex(position);
    CAPTURE(hud.focusedId());
    CAPTURE(next);
    CAPTURE(navigation.jumpTarget(next));
    CAPTURE(duration);
    CHECK_FALSE(result.kind == ui::PlayerHud::Result::Kind::NextChapter);
}
