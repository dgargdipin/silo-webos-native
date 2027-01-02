#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "alloc_counter.hpp"
#include "player/chapter_navigation.hpp"
#include "ui/player_hud.hpp"
#include "ui/shell_paint.hpp"

// Every heap allocation in this binary is counted (test_main.cpp owns the
// global operators), so a "warm frame allocates nothing" claim is measured
// rather than asserted.
namespace {
std::size_t allocations() { return testsupport::testAllocationCount(); }
} // namespace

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
    for (int i = 0; i < 14; ++i) hud.handleKey(RemoteKey::Up, now);
    for (int i = 0; i < 14 && hud.focusedId() != id; ++i) hud.handleKey(RemoteKey::Down, now);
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
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(6000));
    CHECK(hud.visible()); // 4 s idle
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(7000));
    CHECK_FALSE(hud.visible()); // 5 s idle
}

TEST_CASE("PlayerHud: Enter on the timeline arms preview instead of hiding") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);

    focusControl(hud, "player-hud-track");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::None);
    CHECK(hud.visible());
    CHECK(hud.scrubbing());
    // Back discards the armed preview and returns to the HUD without a seek.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.scrubbing());
    CHECK(hud.visible());
    CHECK(hud.focusedId() == "player-hud-track");
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.visible());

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

TEST_CASE("PlayerHud: Back decides from what is on screen, not key timing") {
    const PlayerHudModel model = playing("Movie", 60 * kSecond, 600 * kSecond);
    PlayerHud hud(model, kStart);
    // Idle auto-hide leaves the chrome off screen: the next Back leaves playback.
    hud.update(model, frameAt(int(PlayerHud::kAutoHideDelay.count())));
    REQUIRE_FALSE(hud.visible());
    CHECK(press(hud, RemoteKey::Back, frameAt(int(PlayerHud::kAutoHideDelay.count()))).kind ==
          Kind::Back);

    // Enter reveals the chrome; at the same clock instant Back only hides it.
    const FrameTime same = frameAt(int(PlayerHud::kAutoHideDelay.count()));
    CHECK(press(hud, RemoteKey::Enter, same).kind == Kind::None);
    REQUIRE(hud.visible());
    CHECK(press(hud, RemoteKey::Back, same).kind == Kind::None);
    CHECK_FALSE(hud.visible());
}

TEST_CASE("PlayerHud: explicit scrub preview and commit are clamped and issue one seek") {
    const int64_t duration = 100 * kSecond;

    PlayerHud atStart(playing("Movie", 0, duration), kStart);
    focusControl(atStart, "player-hud-track");
    CHECK(press(atStart, RemoteKey::Left).kind == Kind::None); // preview stays at 0
    CHECK(atStart.scrubbing());
    CHECK(atStart.scrubPreviewNs() == 0);
    CHECK(press(atStart, RemoteKey::Right).kind == Kind::None);
    CHECK(atStart.scrubPreviewNs() == PlayerHud::kSeekStepNs);
    const auto forward = press(atStart, RemoteKey::Enter);
    CHECK(forward.kind == Kind::SeekTo);
    CHECK(forward.positionNs == PlayerHud::kSeekStepNs);
    CHECK_FALSE(atStart.scrubbing());

    PlayerHud nearEnd(playing("Movie", 95 * kSecond, duration), kStart);
    focusControl(nearEnd, "player-hud-track");
    CHECK(press(nearEnd, RemoteKey::Right).kind == Kind::None);
    CHECK(nearEnd.scrubPreviewNs() == duration); // stops at the duration, not past it
    const auto clamped = press(nearEnd, RemoteKey::Enter);
    CHECK(clamped.kind == Kind::SeekTo);
    CHECK(clamped.positionNs == duration);

    PlayerHud atEnd(playing("Movie", duration, duration), kStart);
    focusControl(atEnd, "player-hud-track");
    CHECK(press(atEnd, RemoteKey::Right).kind == Kind::None);
    CHECK(atEnd.scrubPreviewNs() == duration);
    CHECK(press(atEnd, RemoteKey::Enter).kind == Kind::None); // no seek for the same point
    CHECK_FALSE(atEnd.scrubbing());

    PlayerHud backwards(playing("Movie", 25 * kSecond, duration), kStart);
    focusControl(backwards, "player-hud-track");
    CHECK(press(backwards, RemoteKey::Left).kind == Kind::None);
    CHECK(backwards.scrubPreviewNs() == 15 * kSecond);
    const auto back = press(backwards, RemoteKey::Enter);
    CHECK(back.kind == Kind::SeekTo);
    CHECK(back.positionNs == 15 * kSecond);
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

    // Without chapters Enter never claims a chapter action; the transport has
    // play/pause and the ±10 s skips only.
    for (int i = 0; i < 6; ++i) {
        const Kind kind = hud.handleKey(RemoteKey::Enter, kStart).kind;
        CHECK((kind == Kind::TogglePause || kind == Kind::SeekRelative ||
               kind == Kind::None));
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

TEST_CASE("PlayerHud: warm HUD updates allocate zero times") {
    PlayerHudModel model = playing("Movie", 60 * kSecond, 600 * kSecond);
    PlayerHud hud(model, kStart);

    // One snapshot reused across frames, the way a player hands over facts:
    // only the observed fields move.
    ui::HudPlaybackState state;
    state.title = "Movie";
    state.durationNs = 600 * kSecond;

    // Warm the tree: the first update may build whatever it needs.
    for (int second = 60; second < 66; ++second) {
        state.positionNs = second * kSecond;
        hud.updatePlayback(state, frameAt(second * 1000));
    }

    const std::size_t before = allocations();
    for (int second = 66; second < 130; ++second) {
        state.positionNs = second * kSecond;
        hud.updatePlayback(state, frameAt(second * 1000));
        // Three frames inside the same second: nothing but the pose changes.
        hud.updatePlayback(state, frameAt(second * 1000 + 16));
        hud.updatePlayback(state, frameAt(second * 1000 + 33));
    }
    CHECK(allocations() == before);
    // The dirty path still did its work: the clock and the bar moved.
    REQUIRE(element(hud, "player-hud-elapsed") != nullptr);
    CHECK(element(hud, "player-hud-elapsed")->text == "0:02:09");
    REQUIRE(element(hud, "player-hud-progress") != nullptr);
    CHECK(element(hud, "player-hud-progress")->rect.w > 0);
}

TEST_CASE("PlayerHud: a hidden HUD emits no geometry") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    ui::FramePainter painter;
    ui::PaintContext context;
    context.focusedId = hud.focusedId();
    const ui::PoseSource pose = [&hud](std::string_view id) { return hud.pose(id, kStart); };
    context.pose = &pose;

    painter.beginFrame();
    hud.appendTo(painter, context);
    CHECK_FALSE(painter.finish().rectangles.empty());

    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.visible());
    painter.beginFrame();
    hud.appendTo(painter, context);
    const ui::UiFrame hidden = painter.finish();
    CHECK(hidden.rectangles.empty());
    CHECK(hidden.glyphs.empty());
}

TEST_CASE("PlayerHud: the clock label is rewritten in place and only when the second changes") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    const ui::Element* elapsed = element(hud, "player-hud-elapsed");
    REQUIRE(elapsed != nullptr);
    CHECK(elapsed->text == "0:01:00");

    ui::HudPlaybackState state;
    state.title = "Movie";
    state.durationNs = 600 * kSecond;

    // Sub-second movement leaves the drawn digits alone.
    state.positionNs = 60 * kSecond + 400'000'000LL;
    hud.updatePlayback(state, frameAt(0));
    CHECK(element(hud, "player-hud-elapsed")->text == "0:01:00");

    state.positionNs = 64 * kSecond;
    hud.updatePlayback(state, frameAt(1000));
    CHECK(element(hud, "player-hud-elapsed")->text == "0:01:04");
    CHECK(element(hud, "player-hud-duration")->text == "0:10:00");

    // The bar moved in place: the same element, a new width in the same track.
    const ui::Element* fill = element(hud, "player-hud-progress");
    const ui::Element* track = element(hud, "player-hud-track");
    REQUIRE(fill != nullptr);
    REQUIRE(track != nullptr);
    CHECK(fill->rect.w == (64 * track->rect.w) / 600);
}

TEST_CASE("PlayerHud: a playback update that loses the duration drops the whole timeline") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    REQUIRE(element(hud, "player-hud-track") != nullptr);
    REQUIRE(element(hud, "player-hud-elapsed") != nullptr);

    // The session stops reporting a duration: the timeline goes, and no 0:00
    // is invented in its place.
    ui::HudPlaybackState state;
    state.title = "Movie";
    state.positionNs = 60 * kSecond;
    state.durationNs = std::nullopt;
    hud.updatePlayback(state, frameAt(1000));
    CHECK(element(hud, "player-hud-track") == nullptr);
    CHECK(element(hud, "player-hud-elapsed") == nullptr);
    CHECK(element(hud, "player-hud-duration") == nullptr);

    // No timeline means no relative seek either.
    focusControl(hud, "player-hud-play");
    CHECK(press(hud, RemoteKey::Right).kind != Kind::SeekRelative);
}

TEST_CASE("PlayerHud: a chapter list handed over once moves no focus") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    PlayerHud hud(model, kStart);
    CHECK(element(hud, "player-hud-chapters") == nullptr);
    const std::string landing = hud.focusedId();

    auto chapters = std::make_shared<const player::ChapterNavigation>(numberedChapters(3));
    hud.setChapters(chapters);
    REQUIRE(element(hud, "player-hud-chapters") != nullptr);
    CHECK(hud.focusedId() == landing); // the new controls do not steal focus

    // The same list is not a change, whichever owner it arrives with.
    const ui::Element* play = element(hud, "player-hud-play");
    REQUIRE(play != nullptr);
    hud.setChapters(chapters);
    hud.setChapters(std::make_shared<const player::ChapterNavigation>(numberedChapters(3)));
    CHECK(element(hud, "player-hud-play")->text == play->text);
    CHECK(hud.focusedId() == landing);

    hud.setChapters(nullptr);
    CHECK(element(hud, "player-hud-chapters") == nullptr);
}

// Track menus are a mode of the chrome: the rows come from the probe, the
// transport bar opens them, and the HUD owns every key until they close.
namespace {

ui::TrackMenuModel audioTracks(int count, int activeIndex = 0) {
    ui::TrackMenuModel model;
    model.kind = ui::TrackMenuModel::Kind::Audio;
    for (int i = 0; i < count; ++i) {
        ui::TrackRow row;
        row.streamIndex = 10 + i;
        row.title = i == 0 ? "English" : "Commentary " + std::to_string(i);
        row.detail = "AAC 5.1";
        model.rows.push_back(std::move(row));
    }
    model.activeIndex = activeIndex;
    return model;
}

ui::TrackMenuModel subtitleTracks(int count, int activeIndex) {
    ui::TrackMenuModel model;
    model.kind = ui::TrackMenuModel::Kind::Subtitle;
    for (int i = 0; i < count; ++i) {
        ui::TrackRow row;
        row.streamIndex = 20 + i;
        row.title = "English";
        row.detail = "SRT";
        model.rows.push_back(std::move(row));
    }
    model.activeIndex = activeIndex;
    return model;
}

} // namespace

TEST_CASE("PlayerHud: the track controls exist only for the tracks the file carries") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    CHECK(element(hud, "player-hud-audio") == nullptr);
    CHECK(element(hud, "player-hud-subtitles") == nullptr);
    CHECK(hud.trackMenu() == nullptr);

    const std::string landing = hud.focusedId();
    hud.setTrackModel(audioTracks(2));
    REQUIRE(element(hud, "player-hud-audio") != nullptr);
    CHECK(element(hud, "player-hud-audio")->text == "Audio");
    CHECK(element(hud, "player-hud-subtitles") == nullptr);
    CHECK(hud.focusedId() == landing); // the new control does not steal focus

    hud.setTrackModel(subtitleTracks(2, 0));
    REQUIRE(element(hud, "player-hud-subtitles") != nullptr);
    CHECK(element(hud, "player-hud-subtitles")->text == "Subtitles");
    CHECK(hud.focusedId() == landing);

    // A file that carries no subtitle stream never offers to turn subtitles on.
    hud.setTrackModel(subtitleTracks(0, -1));
    CHECK(element(hud, "player-hud-subtitles") == nullptr);
    CHECK(hud.focusedId() == landing);
}

TEST_CASE("PlayerHud: the transport bar opens the audio and the subtitle menu") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    hud.setTrackModel(subtitleTracks(2, 0));

    focusControl(hud, "player-hud-audio");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    REQUIRE(hud.trackMenu() != nullptr);
    CHECK(hud.trackMenu()->model().kind == ui::TrackMenuModel::Kind::Audio);
    CHECK(hud.trackMenu()->focusedRow() == 0); // opens on the stream that is playing

    // One overlay at a time: Back closes the audio menu before the other
    // control can be reached.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    REQUIRE(hud.trackMenu() == nullptr);
    focusControl(hud, "player-hud-subtitles");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    REQUIRE(hud.trackMenu() != nullptr);
    CHECK(hud.trackMenu()->model().kind == ui::TrackMenuModel::Kind::Subtitle);
    CHECK(hud.trackMenu()->focusedRow() == 1); // Off is row 0, the shown track row 1
}

TEST_CASE("PlayerHud: Back closes a track menu and returns to the control that opened it") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    focusControl(hud, "player-hud-audio");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    REQUIRE(hud.trackMenu() != nullptr);

    // Keys belong to the menu: the chrome behind it does not move or hide.
    const std::string row = hud.trackMenu()->focusedId();
    CHECK(press(hud, RemoteKey::Down).kind == Kind::None);
    CHECK(hud.trackMenu()->focusedId() != row);

    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK(hud.trackMenu() == nullptr);
    CHECK(hud.visible());
    CHECK(hud.focusedId() == "player-hud-audio");

    // The chrome is still live: the same Back now closes it.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.visible());
    CHECK(press(hud, RemoteKey::Back).kind == Kind::Back);
}

TEST_CASE("PlayerHud: a track choice reports the stream and closes the menu") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    focusControl(hud, "player-hud-audio");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);

    hud.handleKey(RemoteKey::Down, kStart);
    hud.handleKey(RemoteKey::Down, kStart);
    const PlayerHud::Result result = press(hud, RemoteKey::Enter);
    CHECK(result.kind == Kind::AudioTrack);
    CHECK(result.streamIndex == 12); // the third row's stream, as the probe named it
    CHECK(result.positionNs == 0);
    CHECK(hud.trackMenu() == nullptr);
    CHECK(hud.focusedId() == "player-hud-audio");
}

TEST_CASE("PlayerHud: subtitles can be turned off from the HUD") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(subtitleTracks(2, /*activeIndex=*/0));
    focusControl(hud, "player-hud-subtitles");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    REQUIRE(hud.trackMenu() != nullptr);
    REQUIRE(hud.trackMenu()->focusedRow() == 1);

    CHECK(press(hud, RemoteKey::Up).kind == Kind::None);
    CHECK(hud.trackMenu()->focusedRow() == 0); // Off remains reachable
    const PlayerHud::Result off = press(hud, RemoteKey::Enter);
    CHECK(off.kind == Kind::SubtitlesOff);
    CHECK(off.streamIndex == -1);
    CHECK(hud.trackMenu() == nullptr);

    // The Subtitles options row follows the last track and opens the P0-9
    // controls overlay; the old dead "Subtitle settings" wording is gone.
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    focusControl(hud, "player-hud-subtitles");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    hud.handleKey(RemoteKey::Down, kStart);
    CHECK(hud.trackMenu()->focusedRow() == 2); // Off and two tracks
    hud.handleKey(RemoteKey::Down, kStart);
    CHECK(hud.trackMenu()->focusedRow() == 3); // Subtitles options row
    REQUIRE(ui::findElement(hud.trackMenu()->root(), "track-row-3") != nullptr);
    CHECK(ui::findElement(hud.trackMenu()->root(), "track-row-3")->text == "Subtitles options");
    bool deadSettings = false;
    ui::visitPreorder(hud.trackMenu()->root(), [&](const ui::Element& e, const ui::Element*) {
        if (e.focusable && e.text.find("Subtitle settings") != std::string::npos)
            deadSettings = true;
    });
    CHECK_FALSE(deadSettings);
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::SubtitleSettings);
    REQUIRE(hud.subtitleOptions() != nullptr);
    CHECK(hud.subtitleOptions()->focusedId() == "subtitle-delay");
    CHECK(hud.trackMenu() == nullptr);
}

TEST_CASE("PlayerHud: an open track menu follows the session without moving focus") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(8));
    focusControl(hud, "player-hud-audio");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    const std::string row = hud.trackMenu()->focusedId();
    const int window = hud.trackMenu()->windowStart();

    ui::TrackMenuModel confirmed = audioTracks(8, /*activeIndex=*/3);
    confirmed.pendingIndex = 0;
    hud.setTrackModel(confirmed);
    REQUIRE(hud.trackMenu() != nullptr);
    CHECK(hud.trackMenu()->focusedId() == row);
    CHECK(hud.trackMenu()->windowStart() == window);

    // The chrome does not hide itself under an open menu.
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond),
               frameAt(int(PlayerHud::kAutoHideDelay.count())));
    CHECK(hud.visible());
    CHECK(hud.trackMenu() != nullptr);

    // Closed, the idle deadline applies again.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond),
               frameAt(2 * int(PlayerHud::kAutoHideDelay.count())));
    CHECK_FALSE(hud.visible());
}

TEST_CASE("PlayerHud: opening and closing a warmed track menu allocates nothing") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    hud.setTrackModel(subtitleTracks(2, 0));
    focusControl(hud, "player-hud-audio");

    const auto cycle = [&hud] {
        hud.handleKey(RemoteKey::Enter, frameAt(0));
        hud.handleKey(RemoteKey::Back, frameAt(0));
    };
    cycle();
    cycle(); // warm: the row tree is built once and then reused

    const std::size_t before = allocations();
    for (int i = 0; i < 20; ++i) cycle();
    CHECK(allocations() == before);
    CHECK(hud.trackMenu() == nullptr);
    CHECK(hud.focusedId() == "player-hud-audio");
}

TEST_CASE("PlayerHud: an open track menu is painted over the chrome") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    ui::FramePainter painter;
    ui::PaintContext context;
    context.focusedId = hud.focusedId();
    const ui::PoseSource pose = [&hud](std::string_view id) { return hud.pose(id, kStart); };
    context.pose = &pose;

    painter.beginFrame();
    hud.appendTo(painter, context);
    const std::size_t chrome = painter.finish().rectangles.size();
    CHECK(chrome > 0);

    focusControl(hud, "player-hud-audio");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    painter.beginFrame();
    hud.appendTo(painter, context);
    const ui::UiFrame painted = painter.finish();
    CHECK(painted.rectangles.size() > chrome);
    // An overlay, not a replacement: the frame is never cleared.
    for (const ui::PaintRect& rect : painted.rectangles)
        CHECK(rect.rect != ui::Rect{0, 0, 1920, 1080});

    // Closing the menu takes its geometry off the frame again.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    painter.beginFrame();
    hud.appendTo(painter, context);
    CHECK(painter.finish().rectangles.size() == chrome);
}

// Astra P1.1: the container's chapter name is what the HUD shows, and the next
// chapter with the time left until it is drawn only from observed facts.
TEST_CASE("PlayerHud: the HUD shows the chapter name when the container has one") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3);
    model.chapterName = "0:01:00 - Chapter 2"; // as the attempt's chapter entry names it
    PlayerHud hud(model, kStart);

    REQUIRE(element(hud, "player-hud-chapter") != nullptr);
    CHECK(element(hud, "player-hud-chapter")->text == "0:01:00 - Chapter 2");
    CHECK(element(hud, "player-hud-chapter")->text.find("Chapter 2") != std::string::npos);
}

TEST_CASE("PlayerHud: the HUD shows the next chapter and the time remaining to it") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3); // one minute apart, named
    PlayerHud hud(model, kStart);

    REQUIRE(element(hud, "player-hud-next-chapter") != nullptr);
    CHECK(element(hud, "player-hud-next-chapter")->text == "Next: 0:02:00 - Chapter 3 (0:00:55 left)");

    // The countdown follows the observed position without a rebuild.
    ui::HudPlaybackState state;
    state.title = "Movie";
    state.durationNs = 300 * kSecond;
    state.positionNs = 100 * kSecond;
    hud.updatePlayback(state, frameAt(1000));
    CHECK(element(hud, "player-hud-next-chapter")->text == "Next: 0:02:00 - Chapter 3 (0:00:20 left)");

    // The last chapter has no next one: the line goes.
    state.positionNs = 130 * kSecond;
    hud.updatePlayback(state, frameAt(2000));
    CHECK(element(hud, "player-hud-next-chapter") == nullptr);
}

TEST_CASE("PlayerHud: unknown chapter timing shows nothing rather than 00:00") {
    // No verified position: there is no next chapter to name or time.
    PlayerHudModel noPosition = playing("Movie", std::nullopt, 300 * kSecond);
    noPosition.chapters = numberedChapters(3);
    PlayerHud unknown(noPosition, kStart);
    CHECK(element(unknown, "player-hud-next-chapter") == nullptr);

    // Under a second to the next chapter floors to 0:00:00, so it is not drawn.
    PlayerHudModel nearly = playing("Movie", 119 * kSecond + 500'000'000LL, 300 * kSecond);
    nearly.chapters = numberedChapters(3);
    PlayerHud subSecond(nearly, kStart);
    CHECK(element(subSecond, "player-hud-next-chapter") == nullptr);
    CHECK(element(subSecond, "player-hud-elapsed")->text == "0:01:59"); // a real 0:00 is not shown

    // One second out, the countdown is a fact and is drawn.
    nearly.positionNs = 119 * kSecond;
    PlayerHud oneSecond(nearly, kStart);
    REQUIRE(element(oneSecond, "player-hud-next-chapter") != nullptr);
    CHECK(element(oneSecond, "player-hud-next-chapter")->text ==
          "Next: 0:02:00 - Chapter 3 (0:00:01 left)");
}

TEST_CASE("PlayerHud: the transport names its chapter controls") {
    PlayerHudModel model = playing("Movie", 65 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3);
    PlayerHud hud(model, kStart);

    // "Prev"/"Next" alone is a track or a page; these controls step chapters.
    REQUIRE(element(hud, "player-hud-chapter-prev") != nullptr);
    REQUIRE(element(hud, "player-hud-chapter-next") != nullptr);
    CHECK(element(hud, "player-hud-chapter-prev")->text == "Prev ch");
    CHECK(element(hud, "player-hud-chapter-next")->text == "Next ch");
    CHECK(element(hud, "player-hud-chapters")->text == "Chapters");
}

// Astra P1.1 timeline regression: a pending seek removes the position, and the
// timeline used to go with it - so the next Right moved focus instead of seeking
// again. The geometry stays; only the numbers stop claiming anything.
TEST_CASE("PlayerHud: a pending seek keeps timeline focus") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    focusControl(hud, "player-hud-track");

    ui::HudPlaybackState pending; // the seek has not landed: no verified position
    pending.title = "Movie";
    pending.durationNs = 600 * kSecond;
    hud.updatePlayback(pending, frameAt(100));

    REQUIRE(element(hud, "player-hud-track") != nullptr); // the geometry stayed
    CHECK(element(hud, "player-hud-elapsed")->text.empty()); // and claims no position
    CHECK(element(hud, "player-hud-progress")->rect.w == 0);
    CHECK(hud.focusedId() == "player-hud-track");
    CHECK(press(hud, RemoteKey::Right).kind == Kind::None); // nothing to step from
    CHECK(hud.focusedId() == "player-hud-track");          // focus did not move

    // The seek lands: the same control arms preview from the verified point.
    pending.positionNs = 200 * kSecond;
    hud.updatePlayback(pending, frameAt(300));
    CHECK(element(hud, "player-hud-elapsed")->text == "0:03:20");
    CHECK(hud.focusedId() == "player-hud-track");
    const PlayerHud::Result again = press(hud, RemoteKey::Right);
    CHECK(again.kind == Kind::None);
    CHECK(hud.scrubbing());
    CHECK(hud.scrubPreviewNs() == 210 * kSecond);
    CHECK(hud.focusedId() == "player-hud-track");
}


TEST_CASE("PlayerHud: skip back/forward controls step ten seconds and clamp") {
    const int64_t duration = 100 * kSecond;
    PlayerHud hud(playing("Movie", 30 * kSecond, duration), kStart);
    REQUIRE(element(hud, "player-hud-skip-back") != nullptr);
    REQUIRE(element(hud, "player-hud-skip-forward") != nullptr);
    CHECK(element(hud, "player-hud-skip-back")->text == "-10s");
    CHECK(element(hud, "player-hud-skip-forward")->text == "+10s");

    // Transport focus order: skip-back, play, skip-forward.
    focusControl(hud, "player-hud-skip-back");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::SeekRelative);
    CHECK(press(hud, RemoteKey::Enter).positionNs == -PlayerHud::kSeekStepNs);
    hud.handleKey(RemoteKey::Right, kStart);
    CHECK(hud.focusedId() == "player-hud-play");
    hud.handleKey(RemoteKey::Right, kStart);
    CHECK(hud.focusedId() == "player-hud-skip-forward");
    const auto forward = press(hud, RemoteKey::Enter);
    CHECK(forward.kind == Kind::SeekRelative);
    CHECK(forward.positionNs == PlayerHud::kSeekStepNs);

    // Near the end the delta shortens to land exactly on the duration.
    PlayerHud nearEnd(playing("Movie", 95 * kSecond, duration), kStart);
    focusControl(nearEnd, "player-hud-skip-forward");
    const auto clamped = press(nearEnd, RemoteKey::Enter);
    CHECK(clamped.kind == Kind::SeekRelative);
    CHECK(clamped.positionNs == 5 * kSecond);
    PlayerHud atEnd(playing("Movie", duration, duration), kStart);
    focusControl(atEnd, "player-hud-skip-forward");
    CHECK(press(atEnd, RemoteKey::Enter).kind == Kind::None);

    // Near the start, skip-back clamps to zero and reports nothing at zero.
    PlayerHud nearStart(playing("Movie", 5 * kSecond, duration), kStart);
    focusControl(nearStart, "player-hud-skip-back");
    const auto startClamped = press(nearStart, RemoteKey::Enter);
    CHECK(startClamped.kind == Kind::SeekRelative);
    CHECK(startClamped.positionNs == -5 * kSecond);
    PlayerHud atStart(playing("Movie", 0, duration), kStart);
    focusControl(atStart, "player-hud-skip-back");
    CHECK(press(atStart, RemoteKey::Enter).kind == Kind::None);
}

TEST_CASE("PlayerHud: auto-hide delay is five seconds") {
    CHECK(PlayerHud::kAutoHideDelay == std::chrono::milliseconds(5000));
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(4999));
    CHECK(hud.visible());
    hud.update(playing("Movie", 60 * kSecond, 600 * kSecond), frameAt(5000));
    CHECK_FALSE(hud.visible());
}

TEST_CASE("PlayerHud: chapter starts draw one 2 px tick on the timeline") {
    PlayerHudModel model = playing("Movie", 60 * kSecond, 300 * kSecond);
    model.chapters = numberedChapters(3); // 0, 60 s, 120 s
    PlayerHud hud(model, kStart);
    const ui::Element* track = element(hud, "player-hud-track");
    REQUIRE(track != nullptr);

    std::vector<const ui::Element*> ticks;
    for (int i = 0; i < 8; ++i) {
        const ui::Element* tick =
            element(hud, "player-hud-chapter-tick-" + std::to_string(i));
        if (!tick) break;
        ticks.push_back(tick);
    }
    REQUIRE(ticks.size() == 3);
    CHECK(element(hud, "player-hud-chapter-tick-3") == nullptr);
    for (const ui::Element* tick : ticks) {
        CHECK(tick->rect.w == 2);
        CHECK(tick->rect.y == track->rect.y);
        CHECK(tick->rect.h == track->rect.h);
        CHECK(tick->visible);
    }
    CHECK(ticks[0]->rect.x == track->rect.x);
    CHECK(std::abs(ticks[1]->rect.x - (track->rect.x + track->rect.w / 5)) <= 1);
    CHECK(std::abs(ticks[2]->rect.x - (track->rect.x + 2 * track->rect.w / 5)) <= 1);

    // The ticks follow a progress update without rebuilding or allocating.
    ui::HudPlaybackState state;
    state.title = "Movie";
    state.durationNs = 300 * kSecond;
    state.positionNs = 150 * kSecond;
    hud.updatePlayback(state, frameAt(1000));
    const ui::Element* updatedTrack = element(hud, "player-hud-track");
    REQUIRE(updatedTrack != nullptr);
    CHECK(std::abs(element(hud, "player-hud-chapter-tick-1")->rect.x -
                   (updatedTrack->rect.x + updatedTrack->rect.w / 5)) <= 1);

    // A file without chapters has no ticks; an unknown duration drops them
    // with the timeline.
    PlayerHud noChapters(playing("Movie", 60 * kSecond, 300 * kSecond), kStart);
    CHECK(element(noChapters, "player-hud-chapter-tick-0") == nullptr);
    state.durationNs = std::nullopt;
    hud.updatePlayback(state, frameAt(2000));
    CHECK(element(hud, "player-hud-track") == nullptr);
    CHECK(element(hud, "player-hud-chapter-tick-0") == nullptr);
}


TEST_CASE("PlayerHud: traversal and scrub preview issue no seeks until one explicit commit") {
    PlayerHudModel model = playing("Movie", 60 * kSecond, 600 * kSecond);
    model.chapters = numberedChapters(3);
    PlayerHud hud(model, kStart);
    hud.setTrackModel(audioTracks(2));

    // Traversing every HUD control by direction never emits a media seek.
    const std::vector<RemoteKey> directions = {RemoteKey::Down, RemoteKey::Right,
                                               RemoteKey::Right, RemoteKey::Left,
                                               RemoteKey::Up, RemoteKey::Left};
    for (RemoteKey key : directions) {
        const PlayerHud::Result result = press(hud, key);
        CHECK(result.kind != Kind::SeekRelative);
        CHECK(result.kind != Kind::SeekTo);
    }

    focusControl(hud, "player-hud-track");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::None);
    REQUIRE(hud.scrubbing());
    // The local marker and label are visible while previewing; no media
    // command is produced by any traversal step.
    const ui::Element* marker = element(hud, PlayerHud::kScrubMarkerId);
    const ui::Element* preview = element(hud, PlayerHud::kScrubPreviewId);
    REQUIRE(marker != nullptr);
    REQUIRE(preview != nullptr);
    CHECK(marker->visible);
    CHECK(preview->visible);
    CHECK(preview->text.find("Preview") != std::string::npos);

    for (int i = 0; i < 3; ++i)
        CHECK(press(hud, RemoteKey::Right).kind == Kind::None);
    CHECK(hud.scrubPreviewNs() == 90 * kSecond);
    CHECK(hud.scrubbing());
    // OK commits exactly one absolute seek to the displayed preview.
    const PlayerHud::Result commit = press(hud, RemoteKey::Enter);
    CHECK(commit.kind == Kind::SeekTo);
    CHECK(commit.positionNs == 90 * kSecond);
    CHECK_FALSE(hud.scrubbing());
    CHECK_FALSE(marker->visible);
    CHECK_FALSE(preview->visible);

    // Back discards a later preview without emitting a seek or closing the HUD.
    focusControl(hud, "player-hud-track");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::None);
    CHECK(press(hud, RemoteKey::Right).kind == Kind::None);
    CHECK(hud.scrubbing());
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.scrubbing());
    CHECK(hud.visible());
    CHECK(hud.focusedId() == "player-hud-track");
}

TEST_CASE("PlayerHud: paused, scrubbing and sheets never auto-hide the HUD") {
    PlayerHudModel paused = playing("Movie", 60 * kSecond, 600 * kSecond);
    paused.paused = true;
    PlayerHud pausedHud(paused, kStart);
    pausedHud.update(paused, frameAt(int(PlayerHud::kAutoHideDelay.count()) + 1000));
    CHECK(pausedHud.visible());

    PlayerHud scrubbing(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    focusControl(scrubbing, "player-hud-track");
    REQUIRE(press(scrubbing, RemoteKey::Enter).kind == Kind::None);
    CHECK(scrubbing.scrubbing());
    scrubbing.update(playing("Movie", 60 * kSecond, 600 * kSecond),
                     frameAt(int(PlayerHud::kAutoHideDelay.count()) + 1000));
    CHECK(scrubbing.visible());
    CHECK(scrubbing.scrubbing());

    PlayerHud sheet(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    sheet.setTrackModel(audioTracks(2));
    focusControl(sheet, "player-hud-audio");
    REQUIRE(press(sheet, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    sheet.update(playing("Movie", 60 * kSecond, 600 * kSecond),
                 frameAt(int(PlayerHud::kAutoHideDelay.count()) + 1000));
    CHECK(sheet.visible());
    CHECK(sheet.trackMenu() != nullptr);
}

TEST_CASE("PlayerHud: a top layer owns focus and suppresses the chrome underneath") {
    PlayerHud hud(playing("Movie", 60 * kSecond, 600 * kSecond), kStart);
    hud.setTrackModel(audioTracks(3));
    hud.setTrackModel(subtitleTracks(2, 0));
    focusControl(hud, "player-hud-audio");
    REQUIRE(press(hud, RemoteKey::Enter).kind == Kind::OpenTrackMenu);
    REQUIRE(hud.trackMenu() != nullptr);
    CHECK(hud.hasTopLayer());
    CHECK(hud.topLayerName() == "audio");
    CHECK(hud.activeFocusedId() == hud.trackMenu()->focusedId());
    CHECK(hud.activeFocusedId() != "player-hud-audio");
    // The chrome underneath has no lifted focus while the menu owns input.
    const FrameTime settled = frameAt(200);
    CHECK(hud.pose("player-hud-audio", settled).liftPx == 0.0f);
    CHECK(press(hud, RemoteKey::Down).kind == Kind::None);
    CHECK(hud.trackMenu()->pose(hud.trackMenu()->focusedId(), settled).liftPx > 0.0f);
    // Keys go to the menu, not the suppressed HUD control.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK_FALSE(hud.hasTopLayer());
    CHECK(hud.activeFocusedId() == "player-hud-audio");
}

TEST_CASE("PlayerHud: Next Episode pill appears when nextEpisodeLabel is set and activates cleanly") {
    PlayerHudModel model = playing("The Mentalist — S3 E19 · Every Rose Has Its Thorn",
                                   60 * kSecond, 2500 * kSecond);
    PlayerHud hud(model, kStart);
    CHECK(element(hud, "player-hud-next-ep") == nullptr);

    model.nextEpisodeLabel = "S3 E20";
    model.streamBadge = "4K Dolby Vision · HEVC · DD+ 5.1";
    hud.update(model, frameAt(100));
    REQUIRE(element(hud, "player-hud-next-ep") != nullptr);
    CHECK(element(hud, "player-hud-next-ep")->text.find("S3 E20") != std::string::npos);
    REQUIRE(element(hud, "player-hud-chapter") != nullptr);
    CHECK(element(hud, "player-hud-chapter")->text.find("4K Dolby Vision") != std::string::npos);

    focusControl(hud, "player-hud-next-ep");
    CHECK(press(hud, RemoteKey::Enter).kind == Kind::NextEpisode);
}

TEST_CASE("PlayerHud: focused seek bar thickens in place without solid-white lift or horizontal stretch") {
    PlayerHud hud(playing("Avatar", 590 * kSecond, 9720 * kSecond), kStart);
    focusControl(hud, "player-hud-track");
    REQUIRE(hud.focusedId() == "player-hud-track");

    const ui::FocusPose p = hud.pose("player-hud-track", frameAt(400));
    CHECK(p.scale == doctest::Approx(1.0f));
    CHECK(p.liftPx == doctest::Approx(0.0f));

    const ui::Element* track = element(hud, "player-hud-track");
    const ui::Element* playhead = element(hud, "player-hud-playhead");
    REQUIRE(track != nullptr);
    REQUIRE(playhead != nullptr);

    ui::FramePainter painter;
    painter.beginFrame();
    ui::PoseSource poseFn = [&hud](std::string_view id) {
        return hud.pose(id, frameAt(400));
    };
    ui::PaintContext ctx;
    ctx.focusedId = "player-hud-track";
    ctx.pose = &poseFn;
    painter.append(hud.root(), ctx);
    const ui::UiFrame frame = painter.finish();

    bool foundTrackRect = false;
    bool foundPlayheadRect = false;
    for (const ui::PaintRect& r : frame.rectangles) {
        if (r.rect.x == track->rect.x && r.rect.w == track->rect.w &&
            r.rect.h == track->rect.h + 4) {
            foundTrackRect = true;
            // Must stay translucent so the solid-white elapsed progress bar stays visible.
            CHECK(r.alpha < 180);
            CHECK(r.rect.y == track->rect.y - 2);
        }
        if (r.rect.w == playhead->rect.w + 8 && r.rect.h == playhead->rect.h + 8) {
            foundPlayheadRect = true;
            CHECK(r.rect.x == playhead->rect.x - 4);
            CHECK(r.rect.y == playhead->rect.y - 4);
        }
    }
    CHECK(foundTrackRect);
    CHECK(foundPlayheadRect);
}

TEST_CASE("PlayerHud: scrub preview pill and marker paint unclipped above the seek bar") {
    PlayerHud hud(playing("Psych", 600 * kSecond, 2600 * kSecond), kStart);
    focusControl(hud, "player-hud-track");
    REQUIRE(press(hud, RemoteKey::Right).kind == Kind::None);
    REQUIRE(hud.scrubbing());
    CHECK(hud.scrubPreviewNs() == 610 * kSecond);

    const ui::Element* marker = element(hud, PlayerHud::kScrubMarkerId);
    const ui::Element* preview = element(hud, PlayerHud::kScrubPreviewId);
    const ui::Element* track = element(hud, "player-hud-track");
    REQUIRE(marker != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(track != nullptr);
    CHECK(preview->visible);
    CHECK(marker->visible);
    CHECK(preview->rect.y + preview->rect.h < track->rect.y);
    CHECK(preview->label() == "0:10:10");

    // Paint through FramePainter and verify both the floating pill and the
    // circular scrub knob actually emit non-empty unclipped rectangles!
    ui::FramePainter painter;
    painter.beginFrame();
    ui::PoseSource poseFn = [&hud](std::string_view id) {
        return hud.pose(id, frameAt(400));
    };
    ui::PaintContext ctx;
    ctx.focusedId = "player-hud-track";
    ctx.pose = &poseFn;
    painter.append(hud.root(), ctx);
    const ui::UiFrame frame = painter.finish();

    bool foundPill = false;
    bool foundMarker = false;
    for (const ui::PaintRect& r : frame.rectangles) {
        if (r.rect == preview->rect && r.decoration == ui::Decoration::Glass) foundPill = true;
        if (r.rect == marker->rect) foundMarker = true;
    }
    CHECK(foundPill);
    CHECK(foundMarker);

    // Arming scrub right after a hidden-HUD Right skip (while positionNs is
    // temporarily nullopt during the in-flight seek) must still work seamlessly.
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    CHECK(press(hud, RemoteKey::Back).kind == Kind::None);
    REQUIRE_FALSE(hud.visible());
    const auto skip = press(hud, RemoteKey::Right);
    CHECK(skip.kind == Kind::SeekRelative);
    CHECK(skip.positionNs == 10 * kSecond);
    PlayerHudModel seeking = playing("Psych", 600 * kSecond, 2600 * kSecond);
    seeking.positionNs.reset();
    hud.update(seeking, frameAt(100));
    CHECK(press(hud, RemoteKey::Right).kind == Kind::None);
    CHECK(hud.scrubbing());
    CHECK(hud.scrubPreviewNs() == 620 * kSecond);
}
