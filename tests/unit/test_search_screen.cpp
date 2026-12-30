#include <doctest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "ui/search_screen.hpp"

namespace {

using ui::FrameTime;
using ui::RemoteKey;
using ui::SearchItem;
using ui::SearchScreen;

const FrameTime kNow{};
constexpr int kColumns = 10;

void press(SearchScreen& screen, RemoteKey key) { screen.handleKey(key, kNow); }

void pressRepeated(SearchScreen& screen, RemoteKey key, int times) {
    for (int i = 0; i < times; ++i) press(screen, key);
}

std::string keyId(char c) { return std::string("search-key-") + c; }

// Remote-only scan of the compact keyboard: Up/Left return to the first key
// from either panel, then the rows are walked with the D-pad.
bool focusKey(SearchScreen& screen, const std::string& id) {
    pressRepeated(screen, RemoteKey::Up, 20);
    pressRepeated(screen, RemoteKey::Left, 12);
    for (int row = 0; row < 4; ++row) {
        pressRepeated(screen, RemoteKey::Left, 12);
        for (int col = 0; col < kColumns; ++col) {
            if (screen.focusedId() == id) return true;
            press(screen, RemoteKey::Right);
        }
        press(screen, RemoteKey::Down);
    }
    pressRepeated(screen, RemoteKey::Left, 12);
    for (int i = 0; i < 4; ++i) {
        if (screen.focusedId() == id) return true;
        press(screen, RemoteKey::Right);
    }
    return screen.focusedId() == id;
}

bool typeText(SearchScreen& screen, std::string_view text) {
    for (char c : text) {
        const std::string id = c == ' ' ? std::string(SearchScreen::kSpaceKeyId) : keyId(c);
        if (!focusKey(screen, id)) return false;
        press(screen, RemoteKey::Enter);
    }
    return true;
}

std::string elementText(const SearchScreen& screen, std::string_view id) {
    const ui::Element* e = ui::findElement(screen.root(), id);
    return e ? e->text : std::string("<missing>");
}

std::vector<std::string> resultIds(const SearchScreen& screen) {
    const ui::Element* list = ui::findElement(screen.root(), SearchScreen::kResultsListId);
    if (!list) return {};
    std::vector<std::string> ids;
    for (const ui::Element& child : list->children)
        if (child.id.rfind("search-result-", 0) == 0) ids.push_back(child.id);
    return ids;
}

void checkSingleFocus(const SearchScreen& screen) {
    const std::string& id = screen.focusedId();
    REQUIRE_FALSE(id.empty());
    const ui::Element* focused = ui::findElement(screen.root(), id);
    REQUIRE(focused != nullptr);
    CHECK(focused->visible);
    CHECK(focused->focusable);
    CHECK(focused->enabled);
    CHECK(ui::validateElementIds(screen.root()));
}

} // namespace

TEST_CASE("m3 search types on the compact keyboard and ranks exact over prefix over substring") {
    SearchScreen screen({
        {"zebra", "Zebra", "saved source - http"},
        {"sub", "Antimatrix", "saved source - http"},
        {"prefix", "The Matrix Reloaded", "saved source - http"},
        {"exact", "Matrix", "library - http://host/matrix.mkv"},
        {"mule", "Mule", "library"},
    });

    // Permanent keys and the result list always exist with stable ids.
    for (const char* id : {"search-key-a", "search-key-space", "search-key-backspace",
                           "search-clear", "search-results", "search-results-list"}) {
        CHECK(ui::findElement(screen.root(), id) != nullptr);
    }
    CHECK(screen.focusedId() == "search-key-a"); // the query line is never a focus trap
    CHECK(resultIds(screen).empty());
    CHECK(ui::findElement(screen.root(), "search-empty") != nullptr);

    REQUIRE(typeText(screen, "m"));
    CHECK(screen.query() == "m");
    CHECK(resultIds(screen).size() == 4); // every M title, never Zebra
    CHECK(resultIds(screen) == std::vector<std::string>{"search-result-2", "search-result-3",
                                                         "search-result-4", "search-result-1"});
    CHECK(screen.focusedId() == keyId('m')); // results arriving never steal focus

    REQUIRE(typeText(screen, "atrix"));
    CHECK(screen.query() == "matrix");
    const std::vector<std::string> ranked = resultIds(screen);
    REQUIRE(ranked.size() == 3); // narrowed: Mule and Zebra are gone
    CHECK(ranked[0] == "search-result-3"); // Matrix: exact
    CHECK(ranked[1] == "search-result-2"); // The Matrix Reloaded: word prefix
    CHECK(ranked[2] == "search-result-1"); // Antimatrix: substring
    CHECK(elementText(screen, "search-result-3") ==
          "Matrix - library - http://host/matrix.mkv");
    CHECK(elementText(screen, "search-result-2") ==
          "The Matrix Reloaded - saved source - http");
    CHECK(elementText(screen, "search-result-1") == "Antimatrix - saved source - http");
    CHECK(screen.focusedId() == keyId('x'));
    ui::visitPreorder(screen.root(), [](const ui::Element& e, const ui::Element*) {
        CHECK(e.text.find("Top result") == std::string::npos);
        CHECK(e.text.rfind("#1", 0) != 0);
    });

    // Space, Backspace and Clear are permanent actions on the keyboard.
    REQUIRE(focusKey(screen, std::string(SearchScreen::kSpaceKeyId)));
    press(screen, RemoteKey::Enter);
    CHECK(screen.query() == "matrix ");
    REQUIRE(focusKey(screen, std::string(SearchScreen::kBackspaceKeyId)));
    press(screen, RemoteKey::Enter);
    CHECK(screen.query() == "matrix");
    REQUIRE(focusKey(screen, std::string(SearchScreen::kClearKeyId)));
    press(screen, RemoteKey::Enter);
    CHECK(screen.query().empty());
    CHECK(resultIds(screen).empty());
    checkSingleFocus(screen);
}

TEST_CASE("m3 search keeps result focus across refresh and hands it to the nearest neighbour") {
    std::vector<SearchItem> items = {
        {"a1", "Alpha One", "library"},
        {"a2", "Alpha Two", "library"},
        {"a3", "Alpha Three", "library"},
        {"b1", "Beta", "saved source - http"},
    };
    SearchScreen screen(items);
    REQUIRE(typeText(screen, "alpha"));
    REQUIRE(focusKey(screen, std::string(SearchScreen::kResultsKeyId)));
    press(screen, RemoteKey::Enter); // explicit submit moves focus to the first result
    REQUIRE(screen.focusedId() == "search-result-0");
    const std::vector<std::string> before = resultIds(screen);
    REQUIRE(before == std::vector<std::string>{"search-result-0", "search-result-1",
                                               "search-result-2"});

    // An unrelated item refreshed in: ids and focus survive unchanged.
    items.push_back({"z1", "Zebra", "library"});
    screen.refresh(items, kNow);
    CHECK(resultIds(screen) == before);
    CHECK(screen.focusedId() == "search-result-0");
    checkSingleFocus(screen);

    // A new matching item gets a new stable slot; surviving rows keep their ids.
    items.push_back({"a0", "Alpha Zero", "library"});
    screen.refresh(items, kNow);
    CHECK(screen.focusedId() == "search-result-0");
    // 4 matches fit: the new item appends with its own new stable slot id.
    CHECK(resultIds(screen).size() == 4);
    CHECK(resultIds(screen)[0] == "search-result-0");
    CHECK(resultIds(screen)[1] == "search-result-1");
    CHECK(resultIds(screen)[2] == "search-result-2");
    CHECK(resultIds(screen)[3] == "search-result-5");

    // Focus the second result, then remove it: focus lands on its right neighbour.
    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "search-result-1");
    items.erase(items.begin() + 1); // Alpha Two
    screen.refresh(items, kNow);
    CHECK(screen.focusedId() == "search-result-2");
    checkSingleFocus(screen);

    // A keyboard focus is never pulled into results by a refresh either.
    REQUIRE(focusKey(screen, keyId('q')));
    screen.refresh(items, kNow);
    CHECK(screen.focusedId() == keyId('q'));
    checkSingleFocus(screen);
}

TEST_CASE("m3 search empty query shows recent searches and clear history empties them") {
    SearchScreen screen({
        {"alpha", "Alpha", "library"},
        {"beta", "Beta", "library"},
    });
    REQUIRE(typeText(screen, "alpha"));
    REQUIRE(focusKey(screen, std::string(SearchScreen::kResultsKeyId)));
    press(screen, RemoteKey::Enter); // submit records the query
    CHECK(screen.recentSearches() == std::vector<std::string>{"alpha"});

    REQUIRE(focusKey(screen, std::string(SearchScreen::kClearKeyId)));
    press(screen, RemoteKey::Enter);
    CHECK(screen.query().empty());
    CHECK(elementText(screen, "search-recent-0") == "alpha");
    CHECK(ui::findElement(screen.root(), "search-clear-history") != nullptr);
    CHECK(resultIds(screen).empty());

    // Down from the keyboard enters the right panel's recent rows.
    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "search-recent-0");
    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == std::string(SearchScreen::kClearHistoryId));
    press(screen, RemoteKey::Enter);
    CHECK(screen.recentSearches().empty());
    CHECK(ui::findElement(screen.root(), "search-recent-0") == nullptr);
    CHECK(ui::findElement(screen.root(), std::string(SearchScreen::kClearHistoryId)) == nullptr);
    CHECK(ui::findElement(screen.root(), "search-empty") != nullptr);
    checkSingleFocus(screen);
}

TEST_CASE("m3 search commits non-ascii utf-8 intact and refuses invalid committed text visibly") {
    SearchScreen screen({
        {"amelie", "Amélie", "library"},
        {"cafe", "Café Noir", "saved source - http"},
    });
    std::string error = "stale";
    REQUIRE(screen.commitText("Am\xC3\xA9lie", error)); // Amélie
    CHECK(error.empty());
    CHECK(screen.query() == "Am\xC3\xA9lie");
    CHECK(ui::findElement(screen.root(), "search-error") == nullptr);
    const std::vector<std::string> matched = resultIds(screen);
    REQUIRE(matched.size() == 1);
    CHECK(elementText(screen, matched[0]).find("Amélie") != std::string::npos);

    // Scope copy says honestly what the local search covers.
    CHECK(elementText(screen, "search-scope").find("cached Ether") != std::string::npos);

    // Invalid UTF-8 is refused, visible, and leaves the query untouched.
    const std::string bad = std::string("bad\xFF", 4);
    error.clear();
    CHECK_FALSE(screen.commitText(bad, error));
    CHECK_FALSE(error.empty());
    CHECK(screen.error() == error);
    CHECK(screen.query() == "Am\xC3\xA9lie");
    CHECK(elementText(screen, "search-error") == error);

    // Truncated and oversized commits are refused as well, never truncated.
    error.clear();
    CHECK_FALSE(screen.commitText(std::string("x\xE2\x82", 3), error));
    CHECK_FALSE(error.empty());
    CHECK(screen.query() == "Am\xC3\xA9lie");
    error.clear();
    CHECK_FALSE(screen.commitText(std::string(ui::TextEntry::kMaxLength + 1, 'a'), error));
    CHECK_FALSE(error.empty());
    CHECK(screen.query() == "Am\xC3\xA9lie");
    CHECK(ui::findElement(screen.root(), "search-error") != nullptr);

    // The next accepted commit clears the stale refusal and stays intact.
    error = "stale";
    CHECK(screen.commitText(" Caf\xC3\xA9", error));
    CHECK(error.empty());
    CHECK(screen.query() == "Am\xC3\xA9lie Caf\xC3\xA9");
    CHECK(ui::findElement(screen.root(), "search-error") == nullptr);
    checkSingleFocus(screen);
}

TEST_CASE("m3 search selects exactly the activated result key") {
    SearchScreen screen({
        {"source:one", "Same", "saved source - http"},
        {"source:two", "Same", "saved source - http"},
    });
    REQUIRE(typeText(screen, "same"));
    REQUIRE(focusKey(screen, std::string(SearchScreen::kResultsKeyId)));
    press(screen, RemoteKey::Enter);
    REQUIRE(screen.focusedId() == "search-result-0");
    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "search-result-1");
    const SearchScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(result.kind == SearchScreen::Result::Kind::Open);
    CHECK(result.key == "source:two");

    const SearchScreen::Result back = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(back.kind == SearchScreen::Result::Kind::Back);
}

TEST_CASE("native IME search shows Explore poster grid when empty and keeps poster activation exact") {
    SearchScreen screen(
        {
            {"ether:1", "No Poster Yet", "Remote", "2024 · Movie", ""},
            {"ether:2", "Dune", "Remote", "2021 · Movie", "https://example.invalid/dune.jpg"},
            {"ether:3", "Arrival", "Remote", "2016 · Movie", "https://example.invalid/arrival.jpg"},
        },
        kNow, /*nativeImeMode=*/true);

    REQUIRE(ui::findElement(screen.root(), "search-explore-title") != nullptr);
    CHECK(ui::findElement(screen.root(), "search-empty") == nullptr);
    CHECK(ui::findElement(screen.root(), std::string(SearchScreen::kVoiceKeyId)) == nullptr);
    CHECK(ui::findElement(screen.root(), std::string(SearchScreen::kClearKeyId)) == nullptr);
    CHECK(screen.focusedId() == SearchScreen::kInputKeyId);
    // Down enters the Explore poster grid (poster items prioritized first: Dune, Arrival).
    press(screen, RemoteKey::Down);
    CHECK(screen.focusedId() == "search-result-1");
    const SearchScreen::Result open = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(open.kind == SearchScreen::Result::Kind::Open);
    CHECK(open.key == "ether:2");
    // Once text is entered, Clear appears beside the search capsule (still no Voice button).
    std::string err;
    REQUIRE(screen.commitText("du", err));
    CHECK(ui::findElement(screen.root(), std::string(SearchScreen::kVoiceKeyId)) == nullptr);
    CHECK(ui::findElement(screen.root(), std::string(SearchScreen::kClearKeyId)) != nullptr);
    checkSingleFocus(screen);
}
