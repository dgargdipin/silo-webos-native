#include <doctest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "player/chapter_navigation.hpp"
#include "ui/chapter_menu.hpp"
#include "ui/player_hud.hpp"

using namespace std::chrono_literals;

namespace {

constexpr int64_t kSecond = 1000000000LL;

ui::FrameTime frameAt(int milliseconds) {
    return ui::FrameTime{} + std::chrono::milliseconds(milliseconds);
}

player::Chapter chapter(int64_t startSeconds, int64_t endSeconds, std::string name = {}) {
    return player::Chapter{startSeconds * kSecond, endSeconds * kSecond, std::move(name)};
}

// `count` named chapters one minute apart.
player::ChapterNavigation numberedChapters(int count) {
    std::vector<player::Chapter> chapters;
    for (int i = 0; i < count; ++i)
        chapters.push_back(chapter(i * 60, (i + 1) * 60, "Chapter " + std::to_string(i + 1)));
    return player::ChapterNavigation(std::move(chapters), count * 60 * kSecond);
}

std::string rowId(int index) { return "chapter-menu-row-" + std::to_string(index); }

const ui::Element& row(const ui::ChapterMenu& menu, int index) {
    const ui::Element* e = ui::findElement(menu.root(), rowId(index));
    REQUIRE(e != nullptr);
    return *e;
}

bool marked(const ui::Element& row) {
    return row.text.rfind(ui::ChapterMenu::kCurrentMarker, 0) == 0;
}

int markedCount(const ui::ChapterMenu& menu, int count) {
    int markedRows = 0;
    for (int i = 0; i < count; ++i)
        if (marked(row(menu, i))) ++markedRows;
    return markedRows;
}

} // namespace

TEST_CASE("ChapterMenu: rows show the timestamp and name, the current one marked") {
    const auto chapters = numberedChapters(3);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/1);

    REQUIRE(ui::findElement(menu.root(), rowId(0)) != nullptr);
    CHECK(row(menu, 0).text == "0:00:00 - Chapter 1");
    CHECK(row(menu, 1).text ==
          std::string(ui::ChapterMenu::kCurrentMarker) + "0:01:00 - Chapter 2");
    CHECK(row(menu, 2).text == "0:02:00 - Chapter 3");
    CHECK(markedCount(menu, 3) == 1);
    CHECK(menu.focusedIndex() == 1); // opens on the chapter being watched
    CHECK(menu.currentIndex() == 1);
    CHECK(menu.windowStart() == 0);
}

TEST_CASE("ChapterMenu: Up and Down move exactly one visible focus and clamp at the edges") {
    const auto chapters = numberedChapters(5);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    const ui::FrameTime settled = frameAt(200);

    CHECK(menu.handleKey(ui::RemoteKey::Up, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.focusedIndex() == 0); // Up on the first row clamps

    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.focusedIndex() == 1);
    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.focusedIndex() == 2);

    // One focus pose, on the focused row, after the 120 ms transition.
    int lifted = 0;
    for (int i = 0; i < 5; ++i) {
        const ui::FocusPose pose = menu.pose(rowId(i), settled);
        if (pose.liftPx > 0.0f) {
            ++lifted;
            CHECK(i == 2);
        }
    }
    CHECK(lifted == 1);

    CHECK(menu.handleKey(ui::RemoteKey::Up, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.focusedIndex() == 1);
    while (menu.focusedIndex() < 4) menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedIndex() == 4);
    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.focusedIndex() == 4); // Down on the last row clamps
}

TEST_CASE("ChapterMenu: a long list scrolls inside a bounded window") {
    const auto chapters = numberedChapters(20);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);

    // Exactly the window rows are in the tree: a long list never grows it.
    CHECK(ui::findElement(menu.root(), rowId(ui::ChapterMenu::kVisibleRows)) == nullptr);
    CHECK(ui::findElement(menu.root(), rowId(ui::ChapterMenu::kVisibleRows - 1)) != nullptr);
    CHECK(menu.windowStart() == 0);

    for (int i = 0; i < ui::ChapterMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedIndex() == ui::ChapterMenu::kVisibleRows);
    CHECK(menu.windowStart() == 1); // scrolled by one to keep focus visible
    CHECK(ui::findElement(menu.root(), rowId(0)) == nullptr);
    CHECK(ui::findElement(menu.root(), rowId(ui::ChapterMenu::kVisibleRows)) != nullptr);

    while (menu.focusedIndex() < 19) menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedIndex() == 19);
    CHECK(menu.windowStart() == 20 - ui::ChapterMenu::kVisibleRows);
    CHECK(row(menu, 19).visible);

    // Scrolling back up walks the window back one row at a time.
    for (int i = 0; i < ui::ChapterMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(menu.focusedIndex() == 20 - ui::ChapterMenu::kVisibleRows - 1);
    CHECK(menu.windowStart() == 20 - ui::ChapterMenu::kVisibleRows - 1);
}

TEST_CASE("ChapterMenu: Enter selects the focused chapter and Back closes") {
    const auto chapters = numberedChapters(4);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);

    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(0)) == ui::ChapterMenu::Action::Selected);
    CHECK(menu.focusedIndex() == 0);

    menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(0)) == ui::ChapterMenu::Action::Selected);
    CHECK(menu.focusedIndex() == 2);
    CHECK(chapters.jumpTarget(menu.focusedIndex()) == 120 * kSecond);

    CHECK(menu.handleKey(ui::RemoteKey::Back, frameAt(0)) == ui::ChapterMenu::Action::Dismissed);
    CHECK(menu.handleKey(ui::RemoteKey::Left, frameAt(0)) == ui::ChapterMenu::Action::None);
}

TEST_CASE("ChapterMenu: a file without chapters shows no rows and no fake chapter") {
    const player::ChapterNavigation chapters({}, 1800 * kSecond);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/-1);

    CHECK(menu.focusedId().empty());
    CHECK(menu.focusedIndex() == -1);
    CHECK(ui::findElement(menu.root(), rowId(0)) == nullptr);
    const ui::Element* empty = ui::findElement(menu.root(), "chapter-menu-empty");
    REQUIRE(empty != nullptr);
    CHECK(empty->text == "No chapters");
    CHECK(empty->visible);

    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.handleKey(ui::RemoteKey::Up, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(0)) == ui::ChapterMenu::Action::None);
    CHECK(menu.handleKey(ui::RemoteKey::Back, frameAt(0)) == ui::ChapterMenu::Action::Dismissed);
}

TEST_CASE("ChapterMenu: the current mark follows the observed position, not focus") {
    const auto chapters = numberedChapters(4);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    REQUIRE(marked(row(menu, 0)));

    menu.setCurrentIndex(3);
    CHECK(markedCount(menu, 4) == 1);
    CHECK(marked(row(menu, 3)));
    CHECK_FALSE(marked(row(menu, 0)));
    CHECK(menu.focusedIndex() == 0); // the viewer's focus did not jump

    menu.setCurrentIndex(-1); // position before the first chapter start
    CHECK(markedCount(menu, 4) == 0);
}

TEST_CASE("ChapterMenu: unknown names fall back to the timestamp") {
    const player::ChapterNavigation chapters(
        {chapter(0, 300, "Opening"), chapter(300, 600), chapter(600, 900, "   ")},
        900 * kSecond);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    CHECK(row(menu, 1).text == "0:05:00");
    CHECK(row(menu, 2).text == "0:10:00");
}

TEST_CASE("ChapterMenu: duplicate and zero-length chapters collapse to one row") {
    const player::ChapterNavigation chapters(
        {chapter(0, 0), chapter(0, 0), chapter(60, 60, "Two"), chapter(60, 60, "Two")},
        900 * kSecond);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    REQUIRE(chapters.count() == 2);
    CHECK(row(menu, 1).text == "0:01:00 - Two");
    CHECK(ui::findElement(menu.root(), rowId(2)) == nullptr);
}

TEST_CASE("ChapterMenu: the tree is an overlay, not a full-canvas replacement") {
    const auto chapters = numberedChapters(3);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);

    const ui::Element* panel = ui::findElement(menu.root(), "chapter-menu-panel");
    REQUIRE(panel != nullptr);
    CHECK(panel->visible);
    CHECK(panel->rect.x > 0); // playback stays visible around the panel
    CHECK(panel->rect.y > 0);
    CHECK(panel->rect.w > 0);
    CHECK(panel->rect.h > 0);

    // The window height does not grow with the chapter count.
    const ui::Element* list = ui::findElement(menu.root(), "chapter-menu-list");
    REQUIRE(list != nullptr);
    const int shortListHeight = list->rect.h;
    ui::ChapterMenu longMenu(numberedChapters(40), /*currentIndex=*/0);
    const ui::Element* longList = ui::findElement(longMenu.root(), "chapter-menu-list");
    REQUIRE(longList != nullptr);
    CHECK(longList->rect.h == shortListHeight);
}

// The playback HUD owns the chapter list, so the wiring that matters is the
// HUD's: opening the menu and picking a row must seek to that chapter's start
// through the ordinary seek path.
TEST_CASE("ChapterMenu: a HUD selection seeks to the selected chapter's start") {
    const auto chapters = numberedChapters(3);
    ui::PlayerHudModel model;
    model.title = "Movie";
    model.positionNs = 65 * kSecond;
    model.durationNs = 180 * kSecond;
    model.chapters = chapters;

    ui::PlayerHud hud(model, frameAt(0));
    for (int i = 0; i < 8; ++i) hud.handleKey(ui::RemoteKey::Up, frameAt(0));
    for (int i = 0; i < 8 && hud.focusedId() != "player-hud-chapters"; ++i)
        hud.handleKey(ui::RemoteKey::Down, frameAt(0));
    REQUIRE(hud.focusedId() == "player-hud-chapters");

    CHECK(hud.handleKey(ui::RemoteKey::Enter, frameAt(0)).kind ==
          ui::PlayerHud::Result::Kind::OpenChapterMenu);
    REQUIRE(hud.chapterMenu() != nullptr);
    CHECK(hud.chapterMenu()->focusedIndex() == 1); // opens on the chapter being watched

    hud.handleKey(ui::RemoteKey::Down, frameAt(0));
    hud.handleKey(ui::RemoteKey::Down, frameAt(0));
    const ui::PlayerHud::Result result = hud.handleKey(ui::RemoteKey::Enter, frameAt(0));
    CHECK(result.kind == ui::PlayerHud::Result::Kind::SeekTo);
    CHECK(result.positionNs == chapters.jumpTarget(2));
    CHECK(result.positionNs == 120 * kSecond);
    CHECK(hud.chapterMenu() == nullptr);
}

// The marker is where playback is, focus is where the viewer is: one moves
// without the other.
TEST_CASE("ChapterMenu: chapter list updates its marker without moving focus") {
    const auto chapters = numberedChapters(6);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/1);
    CHECK(menu.focusedIndex() == 1);
    REQUIRE(marked(row(menu, 1)));

    for (int index : {4, 2, 5, 0}) {
        menu.setCurrentIndex(index);
        CHECK(menu.focusedIndex() == 1); // focus stays on the row the viewer chose
        CHECK(menu.currentIndex() == index);
        CHECK(markedCount(menu, 6) == 1);
        CHECK(marked(row(menu, index)));
    }

    // Scrolling with focus moves the window, never the mark.
    const auto longList = numberedChapters(20);
    ui::ChapterMenu scrolling(longList, /*currentIndex=*/4);
    for (int i = 0; i < 8; ++i) scrolling.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(scrolling.focusedIndex() == 12);
    CHECK(scrolling.windowStart() == 5);
    CHECK(scrolling.currentIndex() == 4);
    CHECK(ui::findElement(scrolling.root(), rowId(4)) == nullptr); // the mark scrolled out

    for (int i = 0; i < 8; ++i) scrolling.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(scrolling.focusedIndex() == 4);
    CHECK(scrolling.windowStart() == 4); // the window followed focus back
    CHECK(marked(row(scrolling, 4)));
    int marks = 0;
    for (int i = scrolling.windowStart(); i < scrolling.windowStart() + ui::ChapterMenu::kVisibleRows;
         ++i)
        if (marked(row(scrolling, i))) ++marks;
    CHECK(marks == 1);
}

// Scrolling is a window rewrite, not a rebuild: the tree holds one slot per
// visible row, so a key moves focus and rewrites ids/texts in place (Astra P1.1
// focus and allocation defects).
TEST_CASE("ChapterMenu: scrolling rewrites the window in place without rebuilding the tree") {
    const auto chapters = numberedChapters(20);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    REQUIRE(menu.treeBuilds() == 1);
    const ui::Element* panel = ui::findElement(menu.root(), "chapter-menu-panel");
    const ui::Element* list = ui::findElement(menu.root(), "chapter-menu-list");
    REQUIRE(panel != nullptr);
    REQUIRE(list != nullptr);

    for (int i = 0; i < ui::ChapterMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedIndex() == ui::ChapterMenu::kVisibleRows);
    CHECK(menu.windowStart() == 1);
    CHECK(menu.treeBuilds() == 1); // no key built a tree
    CHECK(ui::findElement(menu.root(), "chapter-menu-panel") == panel);
    CHECK(ui::findElement(menu.root(), "chapter-menu-list") == list);
    // The same slots now show the rows that entered the window.
    CHECK(ui::findElement(menu.root(), rowId(0)) == nullptr);
    CHECK(row(menu, 1).text == "0:01:00 - Chapter 2");
    CHECK(row(menu, ui::ChapterMenu::kVisibleRows).text == "0:08:00 - Chapter 9");

    for (int i = 0; i < ui::ChapterMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(menu.windowStart() == 0);
    CHECK(menu.treeBuilds() == 1);
    CHECK(row(menu, 0).text == std::string(ui::ChapterMenu::kCurrentMarker) + "0:00:00 - Chapter 1");
}

TEST_CASE("ChapterMenu: focus survives a scroll and stays on the row the viewer moved to") {
    const auto chapters = numberedChapters(20);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/4);
    REQUIRE(menu.focusedId() == rowId(4));
    const ui::FrameTime settled = frameAt(200);

    for (int step = 5; step <= 12; ++step) {
        CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)) == ui::ChapterMenu::Action::None);
        CHECK(menu.focusedIndex() == step);
        CHECK(menu.focusedId() == rowId(step));
        // The focused row is laid out inside the window, and only it is lifted.
        CHECK(row(menu, step).visible);
        CHECK(menu.pose(rowId(step), settled).liftPx > 0.0f);
    }
    CHECK(menu.windowStart() == 12 - ui::ChapterMenu::kVisibleRows + 1);

    for (int step = 11; step >= 4; --step) {
        menu.handleKey(ui::RemoteKey::Up, frameAt(0));
        CHECK(menu.focusedIndex() == step);
        CHECK(row(menu, step).visible);
    }
    CHECK(menu.windowStart() == 4);
}

// A playback update closes over the menu while it is open: the mark follows the
// observed position, and neither focus nor the window moves under the viewer.
TEST_CASE("ChapterMenu: a marker update moves neither focus nor the window") {
    const auto chapters = numberedChapters(20);
    ui::ChapterMenu menu(chapters, /*currentIndex=*/0);
    for (int i = 0; i < 10; ++i) menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    const std::string focused = menu.focusedId();
    const int window = menu.windowStart();
    const int builds = menu.treeBuilds();

    for (int index : {5, 9, 12, 2}) {
        menu.setCurrentIndex(index);
        CHECK(menu.focusedId() == focused);
        CHECK(menu.focusedIndex() == 10);
        CHECK(menu.windowStart() == window);
        CHECK(menu.treeBuilds() == builds);
    }
    CHECK_FALSE(marked(row(menu, 5))); // the mark followed the position off row 5
    menu.setCurrentIndex(9);
    CHECK(marked(row(menu, 9)));
    int marks = 0;
    for (int i = menu.windowStart(); i < menu.windowStart() + ui::ChapterMenu::kVisibleRows; ++i)
        if (marked(row(menu, i))) ++marks;
    CHECK(marks == 1);
}

TEST_CASE("Living room: chapter window clears both transport and title at 1080p") {
    ui::ChapterMenu menu(numberedChapters(40), 17);
    const auto* panel = ui::findElement(menu.root(), "chapter-menu-panel");
    REQUIRE(panel);
    CHECK(panel->rect.x >= 1200);
    CHECK(panel->rect.x + panel->rect.w <= 1832);
    CHECK(panel->rect.y + panel->rect.h <= 862);
    CHECK(row(menu, 17).visible);
}
