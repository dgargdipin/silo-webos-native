#include <doctest.h>

#include <filesystem>
#include <fstream>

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
    CHECK(ui::findElement(root, "source-0")->rect == ui::Rect{88, 160, 1744, 72});
    CHECK(screen.focusedId() == "source-0");

    CHECK(screen.handleKey(ui::RemoteKey::Down, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-1");
    CHECK(model.selectedIndex() == 1);
    CHECK(screen.handleKey(ui::RemoteKey::Up, t0) == ui::SourcesScreen::Action::None);
    CHECK(screen.focusedId() == "source-0");
    CHECK(model.selectedIndex() == 0);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::OpenSelected);
    CHECK(screen.handleKey(ui::RemoteKey::Back, t0) == ui::SourcesScreen::Action::Back);
}

TEST_CASE("m3 sources screen empty state is honest") {
    media::SourcesModel model;
    const ui::FrameTime t0{};
    ui::SourcesScreen screen(model, t0);
    REQUIRE(ui::findElement(screen.root(), "sources-empty") != nullptr);
    CHECK(screen.focusedId().empty());
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0) == ui::SourcesScreen::Action::None);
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
