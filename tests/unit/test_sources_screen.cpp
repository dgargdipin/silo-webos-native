#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "ui/sources_screen.hpp"

namespace {

struct TempFile {
    std::filesystem::path path;
    TempFile() {
        path = std::filesystem::temp_directory_path() / "silo-sources-screen.mkv";
        std::ofstream(path) << "x";
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

// A SourcesModel loaded from JSON: local paths that do not exist load as
// unavailable, http URLs as available (availability is re-probed on load).
struct TempModel {
    std::filesystem::path config = std::filesystem::temp_directory_path() / "silo-sources-screen.json";
    media::SourcesModel model;

    TempModel(const std::vector<std::string>& uris, int selected) {
        std::string json = "{\"version\":1,\"selected\":" + std::to_string(selected) + ",\"sources\":[";
        for (std::size_t i = 0; i < uris.size(); ++i) {
            if (i) json += ",";
            json += "{\"uri\":\"" + uris[i] + "\"}";
        }
        json += "]}";
        std::ofstream(config) << json;
        std::string error;
        REQUIRE(model.load(config.string(), error));
        REQUIRE(error.empty());
    }
    ~TempModel() {
        std::error_code ec;
        std::filesystem::remove(config, ec);
    }
};

std::string http(int index) { return "http://host/movie-" + std::to_string(index) + ".mkv"; }

std::vector<std::string> httpList(int count) {
    std::vector<std::string> uris;
    for (int i = 0; i < count; ++i) uris.push_back(http(i));
    return uris;
}

// Row `first`..`first+kVisibleRows-1` are the window; every other row is not
// in the tree, and window rows stack from the list origin at 80 px pitch.
void checkWindow(const ui::Element& root, int count, int first) {
    for (int i = 0; i < count; ++i) {
        const ui::Element* row = ui::findElement(root, "source-" + std::to_string(i));
        const bool shown = i >= first && i < first + ui::SourcesScreen::kVisibleRows;
        REQUIRE((row != nullptr) == shown);
        // The "+ Add source" row occupies the first slot at y=160.
        if (shown) CHECK(row->rect == ui::Rect{88, 240 + (i - first) * 80, 1744, 72});
    }
}

} // namespace

TEST_CASE("m3 sources screen lists rows, moves focus and opens") {
    TempFile media;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(media.path.string(), error));
    REQUIRE(model.add("http://host/movie.mkv", error));

    const ui::FrameTime t0{};
    ui::SourcesScreen screen(model, t0);
    const ui::Element& root = screen.root();
    REQUIRE(ui::findElement(root, "sources-title") != nullptr);
    CHECK(ui::findElement(root, "sources-title")->text == "Sources");
    REQUIRE(ui::findElement(root, "source-0") != nullptr);
    CHECK(ui::findElement(root, "source-0")->text == media.path.string());
    CHECK(ui::findElement(root, "source-0")->rect == ui::Rect{88, 240, 1744, 72});
    REQUIRE(ui::findElement(root, ui::SourcesScreen::kAddRowId) != nullptr);
    CHECK(ui::findElement(root, "sources-status")->rect == ui::Rect{88, 896, 1744, 32});
    CHECK(screen.focusedId() == "source-0");

    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-1");
    CHECK(screen.focusedIndex() == 1);
    CHECK(model.selectedIndex() == 1);
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-0");
    CHECK(model.selectedIndex() == 0);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::OpenSelected);
    CHECK(model.selectedIndex() == screen.focusedIndex());
    CHECK(screen.handleKey(ui::RemoteKey::Back, t0) == ui::SourcesScreen::Action::Back);
}

TEST_CASE("m3 sources screen empty state is honest") {
    media::SourcesModel model;
    const ui::FrameTime t0{};
    ui::SourcesScreen screen(model, t0);
    REQUIRE(ui::findElement(screen.root(), "sources-empty") != nullptr);
    // With nothing registered, focus lands on the add row so a cold TV can
    // register its first source with the remote alone.
    CHECK(screen.focusedId() == ui::SourcesScreen::kAddRowId);
    CHECK(screen.focusedIndex() == -1);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::AddSource);
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);

    // Adding a source and refreshing lands focus on the first row.
    std::filesystem::path p = std::filesystem::temp_directory_path() / "silo-refresh.mkv";
    std::ofstream(p) << "x";
    std::string error;
    REQUIRE(model.add(p.string(), error));
    screen.refresh(t0);
    CHECK(screen.focusedId() == "source-0");
    CHECK(ui::findElement(screen.root(), "sources-empty") == nullptr);
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

TEST_CASE("m3 sources screen opens the persisted selection, window included") {
    TempModel tmp(httpList(20), 11);
    CHECK(tmp.model.selectedIndex() == 11);

    const ui::FrameTime t0{};
    ui::SourcesScreen screen(tmp.model, t0);
    // Focus starts from the model selection instead of the first row, and the
    // window is scrolled so that row is on screen.
    CHECK(screen.focusedId() == "source-11");
    CHECK(screen.focusedIndex() == 11);
    CHECK(tmp.model.selectedIndex() == 11);
    checkWindow(screen.root(), 20, 4);

    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::OpenSelected);
    REQUIRE(tmp.model.selected() != nullptr);
    CHECK(tmp.model.selected()->uri == http(11));
}

TEST_CASE("m3 sources screen scrolls every row of a long list into the window") {
    TempModel tmp(httpList(20), 0);
    const ui::FrameTime t0{};
    ui::SourcesScreen screen(tmp.model, t0);
    checkWindow(screen.root(), 20, 0);
    CHECK(screen.focusedIndex() == 0);

    // Down walks the whole list; the window follows focus one row per move.
    for (int i = 1; i < 20; ++i) {
        CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
        CHECK(screen.focusedIndex() == i);
        CHECK(tmp.model.selectedIndex() == i);
        const ui::Element* row = ui::findElement(screen.root(), "source-" + std::to_string(i));
        REQUIRE(row != nullptr);
        CHECK(row->visible);
        CHECK(row->rect.y >= 240); // below the fixed "+ Add source" row
        CHECK(row->rect.y <= 872); // list bottom (8 rows + add row)
        if (i == 8) checkWindow(screen.root(), 20, 1);
    }
    checkWindow(screen.root(), 20, 12);
    // The bottom of the list clamps instead of wrapping.
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedIndex() == 19);

    // Up walks back to the top and stops there.
    for (int i = 18; i >= 0; --i) {
        CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
        CHECK(screen.focusedIndex() == i);
    }
    checkWindow(screen.root(), 20, 0);
    CHECK(screen.focusedIndex() == 0);
    // Up from the first source lands on the fixed add row.
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == ui::SourcesScreen::kAddRowId);
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedIndex() == 0);
}

TEST_CASE("m3 sources screen focuses unavailable rows and offers recovery actions") {
    TempModel tmp({"/nonexistent/silo-a.mkv", http(1)}, 0);
    REQUIRE(tmp.model.sources().size() == 2);
    REQUIRE_FALSE(tmp.model.sources()[0].available);

    const ui::FrameTime t0{};
    ui::SourcesScreen screen(tmp.model, t0);
    // The persisted selection is unavailable and still holds focus: the remote
    // must be able to reach its recovery actions (Astra P1).
    CHECK(screen.focusedId() == "source-0");
    CHECK(screen.focusedIndex() == 0);
    CHECK(tmp.model.selectedIndex() == 0);

    const ui::Element* unavailable = ui::findElement(screen.root(), "source-0");
    REQUIRE(unavailable != nullptr);
    CHECK(unavailable->visible);
    CHECK(unavailable->focusable);
    CHECK(unavailable->text.find("unavailable") != std::string::npos);
    CHECK(ui::findElement(screen.root(), "source-1")->text == http(1));

    // No row is skipped any more: Down and Up walk the whole list.
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedIndex() == 1);
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedIndex() == 0);

    // Enter on an unavailable row opens the recovery actions instead of the
    // media.
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.recoveryIndex() == 0);
    CHECK(screen.focusedId() == ui::SourcesScreen::kRetryId);
    const ui::Element* retry = ui::findElement(screen.root(), ui::SourcesScreen::kRetryId);
    REQUIRE(retry != nullptr);
    CHECK(retry->visible);
    CHECK(retry->rect.y + retry->rect.h <= 872); // inside the list window
    CHECK(ui::findElement(screen.root(), ui::SourcesScreen::kRemoveId) != nullptr);

    // Exactly one visible focus once the pose hand-off settles.
    const ui::FrameTime settled = t0 + std::chrono::milliseconds(200);
    CHECK(screen.pose("source-0", settled).scale < 1.01f);
    CHECK(screen.pose(ui::SourcesScreen::kRetryId, settled).scale > 1.01f);

    // The pair swaps inside the action set; Enter picks the focused action.
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == ui::SourcesScreen::kRemoveId);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::Remove);
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::Retry);

    // Back closes the actions and returns focus to the row.
    CHECK(screen.handleKey(ui::RemoteKey::Back, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.recoveryIndex() == -1);
    CHECK(screen.focusedId() == "source-0");

    // Available rows still open normally.
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::OpenSelected);
    REQUIRE(tmp.model.selected() != nullptr);
    CHECK(tmp.model.selected()->uri == http(1));
}

TEST_CASE("m3 sources screen keeps a remote-only path out of a list of unavailable sources") {
    TempModel tmp({"/nonexistent/silo-a.mkv", "/nonexistent/silo-b.mkv"}, 1);
    const ui::FrameTime t0{};
    ui::SourcesScreen screen(tmp.model, t0);

    // The persisted selection holds focus even when it is unavailable.
    CHECK(screen.focusedId() == "source-1");
    CHECK(screen.focusedIndex() == 1);
    // Both rows render, honestly labelled and reachable.
    for (const char* id : {"source-0", "source-1"}) {
        const ui::Element* row = ui::findElement(screen.root(), id);
        REQUIRE(row != nullptr);
        CHECK(row->visible);
        CHECK(row->focusable);
        CHECK(row->text.find("unavailable") != std::string::npos);
    }
    CHECK(ui::findElement(screen.root(), "sources-empty") == nullptr);

    // Enter recovers instead of opening; Back and Up still reach every row
    // and the add row, so the screen is never a dead end.
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.recoveryIndex() == 1);
    CHECK(screen.handleKey(ui::RemoteKey::Back, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-1");
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-0");
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == ui::SourcesScreen::kAddRowId);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::AddSource);
}

TEST_CASE("m3 sources screen redacts credentials and query parameters") {
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add("https://user:s3cret@host/movie.mkv?token=abc123&exp=99", error));
    REQUIRE(model.add("http://host/plain.mkv", error));

    const ui::FrameTime t0{};
    ui::SourcesScreen screen(model, t0);
    const ui::Element* signedRow = ui::findElement(screen.root(), "source-0");
    REQUIRE(signedRow != nullptr);
    CHECK(signedRow->text == "https://host/movie.mkv (parameters redacted)");
    CHECK(signedRow->text.find("s3cret") == std::string::npos);
    CHECK(signedRow->text.find("token") == std::string::npos);
    CHECK(signedRow->text.find("abc123") == std::string::npos);
    CHECK(ui::findElement(screen.root(), "source-1")->text == "http://host/plain.mkv");
}


TEST_CASE("m3 sources screen arms recovery by stable source id across row shifts") {
    TempModel tmp({"/nonexistent/silo-a.mkv", "/nonexistent/silo-b.mkv",
                   "http://host/c.mkv"}, 1);
    const ui::FrameTime t0{};
    ui::SourcesScreen screen(tmp.model, t0);
    REQUIRE(screen.focusedId() == "source-1");
    REQUIRE(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::None);
    REQUIRE(screen.recoveryIndex() == 1);
    const std::string armedId = tmp.model.sources()[1].sourceId;
    REQUIRE_FALSE(armedId.empty());
    CHECK(screen.recoverySourceId() == armedId);

    // The earlier row is removed by a newer committed snapshot: the armed
    // confirmation still names the same stable source at its new index.
    REQUIRE(tmp.model.remove(tmp.model.sources()[0].uri));
    screen.refresh(t0);
    CHECK(screen.recoverySourceId() == armedId);
    CHECK(screen.recoveryIndex() == 0);
    CHECK(screen.focusedId() == std::string(ui::SourcesScreen::kRetryId));
    CHECK(tmp.model.sources()[0].sourceId == armedId);

    // Moving the focus to Remove and activating it returns Remove for that
    // same armed target, not for whichever row now occupies index 0 or 1.
    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == std::string(ui::SourcesScreen::kRemoveId));
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::Remove);

    // If the armed target itself disappears, the confirmation closes instead
    // of retargeting a surviving source by index.
    ui::SourcesScreen second(tmp.model, t0);
    REQUIRE(second.focusedId() == "source-0");
    REQUIRE(second.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::None);
    const std::string targetId = tmp.model.sources()[0].sourceId;
    REQUIRE(tmp.model.removeById(targetId));
    second.refresh(t0);
    CHECK(second.recoverySourceId().empty());
    CHECK(second.recoveryIndex() == -1);
}
