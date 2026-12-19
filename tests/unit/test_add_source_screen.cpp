#include <doctest.h>

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "ui/add_source_screen.hpp"

namespace {

using ui::AddSourceScreen;
using ui::FrameTime;
using ui::RemoteKey;

const FrameTime kNow{};
// Two character rows plus the TextEntry action row.
constexpr int kGridRows = 3;

void press(AddSourceScreen& screen, RemoteKey key) { screen.handleKey(key, kNow); }

void pressRepeated(AddSourceScreen& screen, RemoteKey key, int times) {
    for (int i = 0; i < times; ++i) press(screen, key);
}

std::string keyId(char c) { return std::string("text-entry-key-") + c; }

// Remote-only scan: walk the whole grid with arrows until `id` is focused.
// Up always returns to the grid first, so it works from the actions too.
bool focusKey(AddSourceScreen& screen, const std::string& id) {
    pressRepeated(screen, RemoteKey::Up, kGridRows + 1);
    for (int row = 0; row < kGridRows; ++row) {
        pressRepeated(screen, RemoteKey::Left, ui::TextEntry::kColumns);
        for (int col = 0; col < ui::TextEntry::kColumns; ++col) {
            if (screen.focusedId() == id) return true;
            press(screen, RemoteKey::Right);
        }
        if (row + 1 < kGridRows) press(screen, RemoteKey::Down);
    }
    return screen.focusedId() == id;
}

// Grid activations only: no direct value/caret API is used here.
bool typeChar(AddSourceScreen& screen, char c) {
    const std::string id = keyId(c);
    const std::string toggle = std::isalpha(static_cast<unsigned char>(c))
                                   ? "text-entry-key-shift"
                                   : "text-entry-key-symbols";
    for (int i = 0; i < 3 && !ui::findElement(screen.root(), id); ++i) {
        if (!focusKey(screen, toggle)) return false;
        press(screen, RemoteKey::Enter);
    }
    if (!ui::findElement(screen.root(), id)) return false;
    if (!focusKey(screen, id)) return false;
    press(screen, RemoteKey::Enter);
    return true;
}

void typeText(AddSourceScreen& screen, std::string_view text) {
    for (char c : text) REQUIRE(typeChar(screen, c));
}

std::string elementText(const AddSourceScreen& screen, std::string_view id) {
    const ui::Element* e = ui::findElement(screen.root(), id);
    return e ? e->text : std::string("<missing>");
}

// Down from the grid's last row lands on Save; Right then reaches Cancel.
void focusSave(AddSourceScreen& screen) {
    for (int i = 0; i < 5 && screen.focusedId() != "add-source-save"; ++i)
        press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "add-source-save");
}

void checkSingleFocus(const AddSourceScreen& screen) {
    const std::string& id = screen.focusedId();
    REQUIRE_FALSE(id.empty());
    CHECK(ui::findElement(screen.root(), id) != nullptr);
    CHECK(ui::validateElementIds(screen.root())); // ids unique: one match at most
}

} // namespace

TEST_CASE("m3 add source types a url through the grid and submits exactly it") {
    AddSourceScreen screen;
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(elementText(screen, "text-entry-hint") == "https://… or /path/to/file.mkv");
    CHECK(elementText(screen, "text-entry-value") == std::string(1, ui::TextEntry::kCaretMark));

    const std::string url = "https://cdn.example.com/movie.mkv?x=1";
    typeText(screen, url);
    // Unmasked: the real characters with the caret after them, never '*'.
    const std::string shown = elementText(screen, "text-entry-value");
    CHECK(shown == url + ui::TextEntry::kCaretMark);
    CHECK(shown.find('*') == std::string::npos);
    CHECK(ui::findElement(screen.root(), "text-entry-error") == nullptr);

    focusSave(screen);
    const AddSourceScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(result.kind == AddSourceScreen::Result::Kind::Submit);
    CHECK(result.uri == url);

    // An absolute local path is a valid source too.
    AddSourceScreen pathScreen("/tmp/silo-movie.mkv");
    focusSave(pathScreen);
    const AddSourceScreen::Result pathResult = pathScreen.handleKey(RemoteKey::Enter, kNow);
    CHECK(pathResult.kind == AddSourceScreen::Result::Kind::Submit);
    CHECK(pathResult.uri == "/tmp/silo-movie.mkv");
}

TEST_CASE("m3 add source rejects invalid sources inline and keeps the text") {
    struct Case {
        std::string initial;
        std::string needle;
    };
    const Case cases[] = {
        {"", "Enter a URL"},
        {"ftp://host/movie.mkv", "http"},
        {"movie.mkv", "absolute"},
        {"https://host/a b.mkv", "spaces"},
    };
    for (const Case& c : cases) {
        CAPTURE(c.initial);
        AddSourceScreen screen(c.initial);
        focusSave(screen);
        const AddSourceScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
        CHECK(result.kind == AddSourceScreen::Result::Kind::None);
        CHECK(result.uri.empty());
        REQUIRE(ui::findElement(screen.root(), "text-entry-error") != nullptr);
        const std::string error = elementText(screen, "text-entry-error");
        CHECK_FALSE(error.empty());
        CHECK(error.find(c.needle) != std::string::npos);
        // The typed value is preserved, never silently cleared, and focus
        // stays on Save so the owner can retry or cancel.
        CHECK(elementText(screen, "text-entry-value") ==
              c.initial + ui::TextEntry::kCaretMark);
        CHECK(screen.focusedId() == "add-source-save");

        // The next edit clears the stale error.
        press(screen, RemoteKey::Up);
        REQUIRE(focusKey(screen, keyId('a')));
        press(screen, RemoteKey::Enter);
        CHECK(ui::findElement(screen.root(), "text-entry-error") == nullptr);
    }
}

TEST_CASE("m3 add source accepts committed text and done moves to the actions") {
    AddSourceScreen screen;
    std::string error;
    CHECK(screen.commitText("/media/usb/movie.mkv", false, error));
    CHECK(error.empty());
    CHECK(screen.status().empty());
    CHECK(screen.draft() == "/media/usb/movie.mkv");
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(screen.commitText("", true, error));
    CHECK(screen.focusedId() == "add-source-save");
    CHECK_FALSE(screen.commitText("x", false, error));
    CHECK(error == "no text field is active");
}

TEST_CASE("m3 add source cancel never submits") {
    AddSourceScreen screen("https://host/movie.mkv");
    focusSave(screen);
    press(screen, RemoteKey::Right);
    CHECK(screen.focusedId() == "add-source-cancel");
    const AddSourceScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(result.kind == AddSourceScreen::Result::Kind::Cancel);
    CHECK(result.uri.empty());
}

TEST_CASE("m3 add source actions are reachable with Down and Back cancels") {
    AddSourceScreen screen;
    focusSave(screen);
    press(screen, RemoteKey::Right);
    CHECK(screen.focusedId() == "add-source-cancel");
    press(screen, RemoteKey::Right); // clamps at the right edge
    CHECK(screen.focusedId() == "add-source-cancel");
    press(screen, RemoteKey::Left);
    CHECK(screen.focusedId() == "add-source-save");

    // Up returns to the grid key it left from.
    press(screen, RemoteKey::Up);
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    const AddSourceScreen::Result gridBack = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(gridBack.kind == AddSourceScreen::Result::Kind::Cancel);
    CHECK(gridBack.uri.empty());

    AddSourceScreen actions;
    focusSave(actions);
    const AddSourceScreen::Result actionBack = actions.handleKey(RemoteKey::Back, kNow);
    CHECK(actionBack.kind == AddSourceScreen::Result::Kind::Cancel);
    CHECK(actionBack.uri.empty());
}

TEST_CASE("m3 add source keeps exactly one focus target in the tree") {
    AddSourceScreen screen;
    CHECK(ui::findElement(screen.root(), "add-source-title") != nullptr);
    for (auto id : {"add-source-save", "add-source-cancel"}) {
        const ui::Element* action = ui::findElement(screen.root(), id);
        REQUIRE(action != nullptr);
        CHECK(action->visible);
        CHECK(action->focusable);
    }
    checkSingleFocus(screen);

    const std::vector<RemoteKey> keys = {
        RemoteKey::Down, RemoteKey::Down, RemoteKey::Down, RemoteKey::Right, RemoteKey::Up,
        RemoteKey::Left, RemoteKey::Right, RemoteKey::Enter, RemoteKey::LongPress,
        RemoteKey::Down, RemoteKey::Up, RemoteKey::Enter};
    for (RemoteKey key : keys) {
        press(screen, key);
        checkSingleFocus(screen);
    }
}
