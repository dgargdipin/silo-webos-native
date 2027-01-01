#include <doctest.h>

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "ui/player_hud.hpp"
#include "ui/theme.hpp"
#include "ui/track_menu.hpp"

using namespace std::chrono_literals;

namespace {

ui::FrameTime frameAt(int milliseconds) {
    return ui::FrameTime{} + std::chrono::milliseconds(milliseconds);
}

using ui::TrackMenuModel;
using ui::TrackRow;

std::string rowId(int index) { return "track-row-" + std::to_string(index); }

const ui::Element& row(const ui::TrackMenu& menu, int index) {
    const ui::Element* e = ui::findElement(menu.root(), rowId(index));
    REQUIRE(e != nullptr);
    return *e;
}

bool hasRow(const ui::TrackMenu& menu, int index) {
    return ui::findElement(menu.root(), rowId(index)) != nullptr;
}

std::string rowText(const ui::TrackMenu& menu, int index) { return row(menu, index).text; }

bool startsWith(const std::string& text, std::string_view prefix) {
    return text.rfind(prefix, 0) == 0;
}

bool endsWith(const std::string& text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

TrackRow audio(int streamIndex, std::string language, std::string detail = {}) {
    TrackRow row;
    row.streamIndex = streamIndex;
    row.title = std::move(language);
    row.detail = std::move(detail);
    return row;
}

// `count` English tracks named like a real file's, each with a codec detail.
std::vector<TrackRow> englishTracks(int count) {
    std::vector<TrackRow> rows;
    for (int i = 0; i < count; ++i)
        rows.push_back(audio(i + 1, "English", "AAC " + std::to_string(i + 1)));
    return rows;
}

TrackMenuModel audioModel(std::vector<TrackRow> rows, int activeIndex = -1) {
    TrackMenuModel model;
    model.kind = TrackMenuModel::Kind::Audio;
    model.rows = std::move(rows);
    model.activeIndex = activeIndex;
    return model;
}

TrackMenuModel subtitleModel(std::vector<TrackRow> rows, int activeIndex = -1) {
    TrackMenuModel model;
    model.kind = TrackMenuModel::Kind::Subtitle;
    model.rows = std::move(rows);
    model.activeIndex = activeIndex;
    return model;
}

} // namespace

TEST_CASE("TrackMenu: rows show the language, the codec and the labels the file carries") {
    const std::vector<TrackRow> rows = {
        audio(2, "English", "AAC 5.1"),
        audio(3, "French", "AC3 2 channels"),
        TrackRow{4, "Spanish", "AAC stereo", true, "", true, true, true},
    };
    ui::TrackMenu menu;
    menu.update(audioModel(rows, /*activeIndex=*/0));
    menu.open();

    CHECK(rowText(menu, 0) == "* English - AAC 5.1");
    CHECK(rowText(menu, 1) == "French - AC3 2 channels");
    // A language name is what the row leads with: never a bare ISO code.
    CHECK(rowText(menu, 2) ==
          "Spanish - Commentary - Forced - Hearing impaired - AAC stereo");
    const ui::Element* title = ui::findElement(menu.root(), "track-menu-title");
    REQUIRE(title != nullptr);
    CHECK(title->text == "Audio tracks");
    // The dead settings entry is absent from the audio menu too.
    CHECK_FALSE(hasRow(menu, 3));
}

TEST_CASE("TrackMenu: current, pending and refused rows are visually distinct") {
    std::vector<TrackRow> rows = {
        audio(1, "English", "AAC 5.1"),
        audio(2, "English", "AAC stereo"),
        TrackRow{3, "English", "TrueHD 7.1", false, "No route for TrueHD on this output"},
    };
    TrackMenuModel model = audioModel(rows, /*activeIndex=*/0);
    model.pendingIndex = 1;
    ui::TrackMenu menu;
    menu.update(model);
    menu.open();

    CHECK(startsWith(rowText(menu, 0), ui::TrackMenu::kActiveMarker));
    CHECK(endsWith(rowText(menu, 1), ui::TrackMenu::kPendingMarker));
    CHECK(rowText(menu, 2).find("No route for TrueHD on this output") != std::string::npos);
    CHECK(rowText(menu, 0) != rowText(menu, 1));
    CHECK(rowText(menu, 1) != rowText(menu, 2));

    // The refused row is not a control at all, so it carries its own fill
    // instead of the focus-driven button colour.
    CHECK(row(menu, 0).focusable);
    CHECK(row(menu, 1).focusable);
    CHECK_FALSE(row(menu, 2).focusable);
    CHECK_FALSE(row(menu, 0).style.background.has_value());
    REQUIRE(row(menu, 2).style.background.has_value());
    CHECK(row(menu, 2).style.background != ui::theme::kButton);
    CHECK(row(menu, 2).visible);
    CHECK(row(menu, 0).style.background != row(menu, 2).style.background);
}

TEST_CASE("TrackMenu: an unsupported choice shows its reason and cannot be chosen") {
    std::vector<TrackRow> rows = {
        audio(1, "English", "AAC stereo"),
        TrackRow{2, "English", "DTS-HD MA 7.1", false, "This output cannot pass DTS"},
        audio(3, "English", "AAC 5.1"),
    };
    ui::TrackMenu menu;
    menu.update(audioModel(rows));
    menu.open(); // no active row: the first choosable one
    CHECK(menu.focusedRow() == 0);

    // Down skips the refused row: it can never hold focus, so Enter can never
    // choose it.
    menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedRow() == 2);
    CHECK(startsWith(rowText(menu, 1), "English - DTS-HD MA 7.1 - This output cannot pass DTS"));

    const ui::TrackMenuResult choice = menu.handleKey(ui::RemoteKey::Enter, frameAt(0));
    CHECK(choice.kind == ui::TrackMenuResult::Kind::Audio);
    CHECK(choice.streamIndex == 3);

    // An unsupported row whose model carries no reason still says it cannot be
    // chosen, and says nothing it did not observe.
    ui::TrackMenu unsupported;
    unsupported.update(audioModel({TrackRow{7, "German", "E-AC3", false, ""}}));
    unsupported.open();
    CHECK(unsupported.focusedRow() == -1);
    CHECK(rowText(unsupported, 0) ==
          std::string("German - E-AC3 - ") + std::string(ui::TrackMenu::kUnavailableLabel));
    CHECK(unsupported.handleKey(ui::RemoteKey::Enter, frameAt(0)).kind ==
          ui::TrackMenuResult::Kind::None);
}

TEST_CASE("TrackMenu: the subtitles menu offers Off before every track") {
    const std::vector<TrackRow> rows = {audio(3, "English", "SRT"), audio(4, "English", "ASS")};
    ui::TrackMenu menu;
    menu.update(subtitleModel(rows, /*activeIndex=*/1));
    menu.open();

    // Row 0 is Off, then the file's tracks, then the Subtitles options entry.
    CHECK(rowText(menu, 0) == "Off");
    CHECK(rowText(menu, 1) == "English - SRT");
    CHECK(rowText(menu, 2) == "* English - ASS"); // activeIndex 1 is rows[1]
    CHECK(rowText(menu, 3) == "Subtitles options");
    CHECK_FALSE(hasRow(menu, 4));
    CHECK(ui::findElement(menu.root(), rowId(4)) == nullptr);
    CHECK(menu.focusedRow() == 2); // opens on the subtitle being shown

    menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(menu.focusedRow() == 0);
    const ui::TrackMenuResult off = menu.handleKey(ui::RemoteKey::Enter, frameAt(0));
    CHECK(off.kind == ui::TrackMenuResult::Kind::SubtitlesOff);
    CHECK(off.streamIndex == -1);

    // With no subtitle stream selected the Off row is the marked one, and the
    // marks follow the session without moving focus.
    menu.update(subtitleModel(rows, /*activeIndex=*/-1));
    CHECK(menu.focusedRow() == 0);
    CHECK(rowText(menu, 0) == std::string(ui::TrackMenu::kActiveMarker) + "Off");
    CHECK(rowText(menu, 2) == "English - ASS");

    menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(0)).kind ==
          ui::TrackMenuResult::Kind::Subtitle);
}

TEST_CASE("TrackMenu: Back leaves the menu without choosing anything") {
    ui::TrackMenu menu;
    menu.update(audioModel(englishTracks(3), /*activeIndex=*/1));
    menu.open();

    const ui::TrackMenuResult back = menu.handleKey(ui::RemoteKey::Back, frameAt(0));
    CHECK(back.kind == ui::TrackMenuResult::Kind::Back);
    CHECK(back.streamIndex == -1);
    CHECK(menu.focusedRow() == 1); // closing changes no row

    // The ends clamp instead of wrapping, and Left/Right are not menu keys.
    menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(menu.focusedRow() == 0);
    CHECK(menu.handleKey(ui::RemoteKey::Left, frameAt(0)).kind == ui::TrackMenuResult::Kind::None);
    CHECK(menu.handleKey(ui::RemoteKey::Right, frameAt(0)).kind == ui::TrackMenuResult::Kind::None);
    CHECK(menu.focusedRow() == 0);
}

TEST_CASE("TrackMenu: a selection update keeps focus and the scroll window") {
    ui::TrackMenu menu;
    menu.update(subtitleModel(englishTracks(10), /*activeIndex=*/0));
    menu.open();
    CHECK(menu.focusedRow() == 1); // the active track, after Off

    for (int i = 0; i < 8; ++i) menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedRow() == 9);
    const int window = menu.windowStart();
    CHECK(window == 4); // the window followed focus down

    // The session confirms a switch: the marks move, the viewer's focus and the
    // window do not.
    TrackMenuModel model = subtitleModel(englishTracks(10), /*activeIndex=*/5);
    model.pendingIndex = 8;
    menu.update(model);
    CHECK(menu.focusedRow() == 9);
    CHECK(menu.windowStart() == window);
    CHECK(startsWith(rowText(menu, 6), ui::TrackMenu::kActiveMarker)); // rows[5] is row 6
    CHECK(endsWith(rowText(menu, 9), ui::TrackMenu::kPendingMarker));
    // The old mark is gone and exactly one row still carries it.
    int marked = 0;
    for (int index = window; index < window + ui::TrackMenu::kVisibleRows; ++index) {
        if (!startsWith(rowText(menu, index), ui::TrackMenu::kActiveMarker)) continue;
        ++marked;
        CHECK(index == 6);
    }
    CHECK(marked == 1);

    // An unrelated update (no marks at all) leaves both where they are.
    menu.update(subtitleModel(englishTracks(10)));
    CHECK(menu.focusedRow() == 9);
    CHECK(menu.windowStart() == window);
}

TEST_CASE("TrackMenu: a long list scrolls inside a bounded window") {
    ui::TrackMenu menu;
    menu.update(audioModel(englishTracks(20), /*activeIndex=*/0));
    menu.open();
    CHECK(menu.focusedRow() == 0);
    CHECK(menu.windowStart() == 0);

    // Exactly the window rows are in the tree: a long list never grows it.
    CHECK(hasRow(menu, ui::TrackMenu::kVisibleRows - 1));
    CHECK_FALSE(hasRow(menu, ui::TrackMenu::kVisibleRows));

    for (int i = 0; i < ui::TrackMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedRow() == ui::TrackMenu::kVisibleRows);
    CHECK(menu.windowStart() == 1); // scrolled by one to keep focus visible
    CHECK_FALSE(hasRow(menu, 0));
    CHECK(hasRow(menu, ui::TrackMenu::kVisibleRows));

    while (menu.focusedRow() < 19) menu.handleKey(ui::RemoteKey::Down, frameAt(0));
    CHECK(menu.focusedRow() == 19);
    CHECK(menu.windowStart() == 20 - ui::TrackMenu::kVisibleRows);
    CHECK(row(menu, 19).visible);
    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)).kind == ui::TrackMenuResult::Kind::None);
    CHECK(menu.focusedRow() == 19);

    // Walking back up carries the window with it, one row at a time.
    for (int i = 0; i < ui::TrackMenu::kVisibleRows; ++i)
        menu.handleKey(ui::RemoteKey::Up, frameAt(0));
    CHECK(menu.focusedRow() == 20 - ui::TrackMenu::kVisibleRows - 1);
    CHECK(menu.windowStart() == menu.focusedRow());
}

TEST_CASE("TrackMenu: a channel count is printed as a count, never as a layout") {
    // Only a layout the probe read is printed as one.
    CHECK(ui::audioTrackDetail("AAC", "5.1", 6) == "AAC 5.1");
    CHECK(ui::audioTrackDetail("TrueHD", "7.1", 8) == "TrueHD 7.1");
    // A count with no layout stays a count: nothing invents "5.1" from six
    // channels, and the singular is not pluralised.
    CHECK(ui::audioTrackDetail("AAC", "", 6) == "AAC 6 channels");
    CHECK(ui::audioTrackDetail("AC3", "", 2) == "AC3 2 channels");
    CHECK(ui::audioTrackDetail("AAC", "", 1) == "AAC 1 channel");
    CHECK(ui::audioTrackDetail("AAC", "", 0) == "AAC");
    CHECK(ui::audioTrackDetail("", "", 6) == "6 channels");

    // The subtitle menu says what the file carries - a format, never a speaker
    // layout it does not have.
    const std::vector<TrackRow> rows = {
        audio(3, "English", "SRT"),
        audio(4, "English", "ASS"),
        TrackRow{5, "English", "", true, "", false, true, false},
    };
    ui::TrackMenu menu;
    menu.update(subtitleModel(rows, /*activeIndex=*/0));
    menu.open();
    for (int index = 0; index < 4; ++index) {
        const std::string text = rowText(menu, index);
        CHECK(text.find("5.1") == std::string::npos);
        CHECK(text.find("7.1") == std::string::npos);
        CHECK(text.find("channel") == std::string::npos);
    }
    CHECK(rowText(menu, 3) == "English - Forced");
}

TEST_CASE("TrackMenu: an empty audio model offers nothing to choose") {
    ui::TrackMenu menu;
    menu.update(audioModel({}));
    menu.open();

    CHECK(menu.focusedRow() == -1);
    CHECK(menu.focusedId().empty());
    CHECK_FALSE(hasRow(menu, 0));
    CHECK(menu.handleKey(ui::RemoteKey::Down, frameAt(0)).kind == ui::TrackMenuResult::Kind::None);
    CHECK(menu.handleKey(ui::RemoteKey::Up, frameAt(0)).kind == ui::TrackMenuResult::Kind::None);
    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(0)).kind ==
          ui::TrackMenuResult::Kind::None);
    CHECK(menu.handleKey(ui::RemoteKey::Back, frameAt(0)).kind == ui::TrackMenuResult::Kind::Back);
}

TEST_CASE("TrackMenu: the menu is an overlay, not a full-canvas replacement") {
    ui::TrackMenu menu;
    menu.update(subtitleModel(englishTracks(3), /*activeIndex=*/0));
    menu.open();

    const ui::Element* panel = ui::findElement(menu.root(), "track-menu-panel");
    REQUIRE(panel != nullptr);
    CHECK(panel->visible);
    CHECK(panel->rect.x > 0); // playback stays visible around the panel
    CHECK(panel->rect.y > 0);
    CHECK(panel->rect.w > 0);
    CHECK(panel->rect.h > 0);
    // The panel never reaches down into the transport bar it was opened from.
    CHECK(panel->rect.y + panel->rect.h <= 700);

    // The window height does not grow with the track count.
    const ui::Element* list = ui::findElement(menu.root(), "track-menu-list");
    REQUIRE(list != nullptr);
    const int shortList = list->rect.h;
    ui::TrackMenu longMenu;
    longMenu.update(subtitleModel(englishTracks(40), /*activeIndex=*/0));
    longMenu.open();
    const ui::Element* longList = ui::findElement(longMenu.root(), "track-menu-list");
    REQUIRE(longList != nullptr);
    CHECK(longList->rect.h == shortList);
}

// One visible focus, on the row the session reports as playing: opening a menu
// never leaves the viewer without a lift.
TEST_CASE("TrackMenu: opening lands focus on the row that is playing") {
    ui::TrackMenu menu;
    menu.update(audioModel(englishTracks(4), /*activeIndex=*/2));
    menu.open();
    CHECK(menu.focusedRow() == 2);
    CHECK(menu.focusedId() == rowId(2));

    // An active row that cannot be chosen lands on the first row that can.
    ui::TrackMenu refusedActive;
    refusedActive.update(audioModel(
        {TrackRow{1, "English", "TrueHD 7.1", false, "No route"}, audio(2, "English", "AAC")},
        /*activeIndex=*/0));
    refusedActive.open();
    CHECK(refusedActive.focusedRow() == 1);
}


TEST_CASE("TrackMenu: the Subtitles options row reports the settings action") {
    ui::TrackMenu menu;
    menu.update(subtitleModel({audio(3, "English", "SRT")}, /*activeIndex=*/0));
    menu.open();
    menu.handleKey(ui::RemoteKey::Down, frameAt(0)); // options is row 2
    CHECK(menu.focusedRow() == 2);
    const ui::TrackMenuResult result = menu.handleKey(ui::RemoteKey::Enter, frameAt(0));
    CHECK(result.kind == ui::TrackMenuResult::Kind::SubtitleOptions);
    CHECK(result.streamIndex == -1);
    // The audio menu has no options row: a track list there ends at its last row.
    ui::TrackMenu audioMenu;
    audioMenu.update(audioModel(englishTracks(1), 0));
    audioMenu.open();
    CHECK_FALSE(hasRow(audioMenu, 1));
}

TEST_CASE("Living room: track labels translate probe tokens without changing stream selection") {
    ui::TrackMenu menu;
    menu.update(subtitleModel({audio(13, "eng", "hdmv_pgs_subtitle"), audio(25, "hin", "subrip")}, 0));
    menu.open();
    CHECK(row(menu, 1).label().find("English · PGS") != std::string::npos);
    CHECK(row(menu, 2).label() == "Hindi · SRT");
    menu.handleKey(ui::RemoteKey::Down, frameAt(20));
    CHECK(menu.handleKey(ui::RemoteKey::Enter, frameAt(40)).streamIndex == 25);
}
