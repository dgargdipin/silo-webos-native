#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "player/chapter_navigation.hpp"
#include "ui/player_hud.hpp"

using namespace std::chrono_literals;

namespace {

constexpr int64_t kSecond = 1000000000LL;

using ui::FrameTime;
using ui::PlayerHud;
using ui::PlayerHudModel;
using ui::RemoteKey;
using Kind = ui::PlayerHud::Result::Kind;

const FrameTime kStart{};

FrameTime frameAt(int milliseconds) {
    return FrameTime{} + std::chrono::milliseconds(milliseconds);
}

player::Chapter chapter(int64_t startSeconds, int64_t endSeconds, std::string name = {}) {
    return player::Chapter{startSeconds * kSecond, endSeconds * kSecond, std::move(name)};
}

// `count` named chapters one minute apart, starting at 0.
player::ChapterNavigation numberedChapters(int count) {
    std::vector<player::Chapter> chapters;
    for (int i = 0; i < count; ++i)
        chapters.push_back(chapter(i * 60, (i + 1) * 60, "Chapter " + std::to_string(i + 1)));
    return player::ChapterNavigation(std::move(chapters), count * 60 * kSecond);
}

PlayerHudModel playing(std::string title, std::optional<int64_t> positionNs,
                       std::optional<int64_t> durationNs) {
    PlayerHudModel model;
    model.title = std::move(title);
    model.positionNs = positionNs;
    model.durationNs = durationNs;
    return model;
}

// Walks the focused controls from the first one down to `id`, so the test does
// not depend on the landing control.
void focusControl(PlayerHud& hud, std::string_view id, FrameTime now = kStart) {
    for (int i = 0; i < 8; ++i) hud.handleKey(RemoteKey::Up, now);
    for (int i = 0; i < 8 && hud.focusedId() != id; ++i) hud.handleKey(RemoteKey::Down, now);
    REQUIRE(hud.focusedId() == std::string(id));
}

const ui::Element* element(const PlayerHud& hud, std::string_view id) {
    return ui::findElement(hud.root(), id);
}

PlayerHud::Result press(PlayerHud& hud, RemoteKey key, FrameTime now = kStart) {
    return hud.handleKey(key, now);
}

// Number of controls whose focus pose is lifted after the 120 ms transition.
int liftedControls(const PlayerHud& hud, FrameTime now) {
    int lifted = 0;
    ui::visitPreorder(hud.root(), [&](const ui::Element& e, const ui::Element*) {
        if (e.focusable && e.visible && hud.pose(e.id, now).liftPx > 0.0f) ++lifted;
    });
    return lifted;
}

} // namespace

TEST_CASE("PlayerHud: auto-hide fires on the idle deadline, not before") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    CHECK(hud.visible());

    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(0));
    CHECK(hud.visible());
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(1000));
    CHECK(hud.visible());
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond),
               frameAt(int(PlayerHud::kAutoHideDelay.count()) - 1));
    CHECK(hud.visible());
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond),
               frameAt(int(PlayerHud::kAutoHideDelay.count())));
    CHECK_FALSE(hud.visible());
}

TEST_CASE("PlayerHud: any key restarts the idle deadline") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);

    hud.handleKey(RemoteKey::Up, frameAt(2000)); // focus move counts as activity
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(4000));
    CHECK(hud.visible()); // 2 s idle
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(5000));
    CHECK_FALSE(hud.visible()); // 3 s idle
}

TEST_CASE("PlayerHud: Enter toggles the chrome") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);

    focusControl(hud, "player-hud-track");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    CHECK_FALSE(hud.visible()); // Enter on the timeline dismisses it

    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    CHECK(hud.visible()); // Enter brings it back, keeping the focus
    CHECK(hud.focusedId() == "player-hud-track");

    focusControl(hud, "player-hud-play");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::TogglePause);
    CHECK(hud.visible()); // operating a control does not dismiss the chrome
}

TEST_CASE("PlayerHud: Back closes the chrome before leaving playback") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);

    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.visible());
    CHECK(press(hud, RemoteKey::Back).kind == Kind::Back);
}

TEST_CASE("PlayerHud: relative seek is clamped to the observed bounds") {
    const int64_t duration = 100 * kSecond;

    PlayerHud atStart(playing("Movie", 0, duration), kStart);
    focusControl(atStart, "player-hud-track");
    CHECK(press(atStart, RemoteKey::Left).kind == Kind::None); // nothing before 0
    const auto forward = press(atStart, RemoteKey::Right);
    CHECK(forward.kind == Kind::SeekRelative);
    CHECK(forward.positionNs == PlayerHud::kSeekStepNs);

    PlayerHud nearEnd(playing("Movie", 95 * kSecond, duration), kStart);
    focusControl(nearEnd, "player-hud-track");
    const auto clamped = press(nearEnd, RemoteKey::Right);
    CHECK(clamped.kind == Kind::SeekRelative);
    CHECK(clamped.positionNs == 5 * kSecond); // stops at the duration, not past it

    PlayerHud atEnd(playing("Movie", duration, duration), kStart);
    focusControl(atEnd, "player-hud-track");
    CHECK(press(atEnd, RemoteKey::Right).kind == Kind::None);

    PlayerHud backwards(playing("Movie", 25 * kSecond, duration), kStart);
    focusControl(backwards, "player-hud-track");
    const auto back = press(backwards, RemoteKey::Left);
    CHECK(back.kind == Kind::SeekRelative);
    CHECK(back.positionNs == -PlayerHud::kSeekStepNs);
}

TEST_CASE("PlayerHud: an unknown duration shows no timeline and invents no seek") {
    PlayerHud hud(playing("Movie", 60 * kSecond, std::nullopt), kStart);
    CHECK(element(hud, "player-hud-track") == nullptr);
    CHECK(element(hud, "player-hud-elapsed") == nullptr);
    CHECK(element(hud, "player-hud-duration") == nullptr);

    // No timeline exists, so no control can ask for a relative seek.
    const std::vector<std::string> controls = {"player-hud-play", "player-hud-track"};
    for (const std::string& id : controls) {
        if (element(hud, id) == nullptr) continue;
        focusControl(hud, id);
        CHECK(press(hud, RemoteKey::Left).kind != Kind::SeekRelative);
        CHECK(press(hud, RemoteKey::Right).kind != Kind::SeekRelative);
    }
}

TEST_CASE("PlayerHud: unknown position or duration renders no numbers") {
    PlayerHud unknownPosition(playing("Movie", std::nullopt, 600 * kSecond), kStart);
    CHECK(element(unknownPosition, "player-hud-elapsed") == nullptr);
    CHECK(element(unknownPosition, "player-hud-duration") == nullptr);
    CHECK(element(unknownPosition, "player-hud-track") == nullptr);

    PlayerHud unknownDuration(playing("Movie", 60 * kSecond, std::nullopt), kStart);
    CHECK(element(unknownDuration, "player-hud-elapsed") == nullptr);
    CHECK(element(unknownDuration, "player-hud-duration") == nullptr);

    PlayerHud known(playing("Movie", 65 * kSecond, 600 * kSecond), kStart);
    REQUIRE(element(known, "player-hud-elapsed") != nullptr);
    CHECK(element(known, "player-hud-elapsed")->text == "0:01:05");
    REQUIRE(element(known, "player-hud-duration") != nullptr);
    CHECK(element(known, "player-hud-duration")->text == "0:10:00");
}

TEST_CASE("PlayerHud: the title and the observed play state are shown") {
    PlayerHud playingHud(playing("The Movie", 60 * kSecond, 600 * kSecond), kStart);
    REQUIRE(element(playingHud, "player-hud-title") != nullptr);
    CHECK(element(playingHud, "player-hud-title")->text == "The Movie");
    REQUIRE(element(playingHud, "player-hud-play") != nullptr);
    CHECK(element(playingHud, "player-hud-play")->text == "Pause");

    PlayerHudModel paused = playing("The Movie", 60 * kSecond, 600 * kSecond);
    paused.paused = true;
    PlayerHud pausedHud(paused, kStart);
    REQUIRE(element(pausedHud, "player-hud-play") != nullptr);
    CHECK(element(pausedHud, "player-hud-play")->text == "Play");
}

TEST_CASE("PlayerHud: chapter prev and next stop at the edges") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3);
    PlayerHud hud(model, kStart);

    focusControl(hud, "player-hud-chapter-prev");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::PrevChapter);
    focusControl(hud, "player-hud-chapter-next");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::NextChapter);

    // First chapter: there is no chapter before it.
    model.positionNs = 10 * kSecond;
    hud.update(model, kStart);
    focusControl(hud, "player-hud-chapter-prev");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    focusControl(hud, "player-hud-chapter-next");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::NextChapter);

    // Last chapter: there is no chapter after it.
    model.positionNs = 130 * kSecond;
    hud.update(model, kStart);
    focusControl(hud, "player-hud-chapter-next");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    focusControl(hud, "player-hud-chapter-prev");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::PrevChapter);
}

TEST_CASE("PlayerHud: a position before the first chapter still offers Next") {
    const player::ChapterNavigation chapters({chapter(60, 120, "Opening"), chapter(120, 180)},
                                             180 * kSecond);
    PlayerHudModel model = playing("Movie", 10 * kSecond, 180 * kSecond);
    model.chapters = chapters;
    PlayerHud hud(model, kStart);

    CHECK(element(hud, "player-hud-chapter") == nullptr); // no chapter holds the position
    focusControl(hud, "player-hud-chapter-prev");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    focusControl(hud, "player-hud-chapter-next");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::NextChapter);
}

TEST_CASE("PlayerHud: a file without chapters has no chapter controls") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);

    CHECK(element(hud, "player-hud-chapter-prev") == nullptr);
    CHECK(element(hud, "player-hud-chapter-next") == nullptr);
    CHECK(element(hud, "player-hud-chapters") == nullptr);
    CHECK(element(hud, "player-hud-chapter") == nullptr);
    CHECK(hud.chapterMenu() == nullptr);

    // The only controls left are the timeline and play/pause: Enter never
    // claims a chapter action.
    for (int i = 0; i < 6; ++i) {
        CHECK(hud.handleKey(RemoteKey::Enter, kStart).kind == Kind::TogglePause);
        hud.handleKey(RemoteKey::Down, kStart);
    }

    // An empty chapter list is not a chapter control either.
    PlayerHudModel empty = playing("Movie", 60 * kSecond, 600 * kSecond);
    empty.chapters = player::ChapterNavigation({}, 600 * kSecond);
    PlayerHud emptyHud(empty, kStart);
    CHECK(element(emptyHud, "player-hud-chapters") == nullptr);
}

TEST_CASE("PlayerHud: an empty chapter name falls back to its timestamp") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3);
    model.chapterName = {};
    PlayerHud hud(model, kStart);
    REQUIRE(element(hud, "player-hud-chapter") != nullptr);
    CHECK(element(hud, "player-hud-chapter")->text == "0:01:00");

    model.chapterName = "0:01:00 - Chapter 2";
    hud.update(model, kStart);
    REQUIRE(element(hud, "player-hud-chapter") != nullptr);
    CHECK(element(hud, "player-hud-chapter")->text == "0:01:00 - Chapter 2");
}

TEST_CASE("PlayerHud: Back closes the chapter list before the chrome") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3);
    PlayerHud hud(model, kStart);

    focusControl(hud, "player-hud-chapters");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::OpenChapterMenu);
    REQUIRE(hud.chapterMenu() != nullptr);

    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK(hud.chapterMenu() == nullptr);
    CHECK(hud.visible());

    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.visible());
    CHECK(press(hud, RemoteKey::Back).kind == Kind::Back);
}

TEST_CASE("PlayerHud: the panel is an overlay over an unobstructed frame") {
    PlayerHudModel model = playing("Movie", 60 * kSecond, 600 * kSecond);
    model.chapters = numberedChapters(3);
    PlayerHud hud(model, frameAt(0));

    const ui::Element* root = element(hud, "player-hud-root");
    REQUIRE(root != nullptr);
    CHECK_FALSE(root->style.background.has_value()); // no full-canvas clear
    CHECK(root->rect.w == 1920);
    CHECK(root->rect.h == 1080);

    const ui::Element* panel = element(hud, "player-hud-panel");
    REQUIRE(panel != nullptr);
    CHECK(panel->style.background.has_value());
    CHECK(panel->visible);
    CHECK(panel->rect.x > 0); // the video stays visible around the panel
    CHECK(panel->rect.y > 0);
    CHECK(panel->rect.w < 1920);
    CHECK(panel->rect.h < 1080);

    // Exactly one visible focus after the transition settles.
    CHECK(liftedControls(hud, frameAt(200)) == 1);
    hud.handleKey(RemoteKey::Down, frameAt(200));
    CHECK(liftedControls(hud, frameAt(400)) == 1);
}

TEST_CASE("PlayerHud: the timeline is only as long as the observed position") {
    PlayerHud atStart(playing("Movie", 0, 100 * kSecond), kStart);
    const ui::Element* empty = element(atStart, "player-hud-progress");
    REQUIRE(empty != nullptr);
    CHECK(empty->rect.w == 0);
    CHECK_FALSE(empty->visible); // a 0 px fill is not painted

    PlayerHud middle(playing("Movie", 50 * kSecond, 100 * kSecond), kStart);
    const ui::Element* track = element(middle, "player-hud-track");
    const ui::Element* fill = element(middle, "player-hud-progress");
    REQUIRE(track != nullptr);
    REQUIRE(fill != nullptr);
    CHECK(fill->rect.w == track->rect.w / 2);
    CHECK(fill->visible);
}
