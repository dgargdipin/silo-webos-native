#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/text_entry.hpp"

namespace ui {

// One searchable local item: a saved source or a library title. `key` is the
// caller's opaque identity and is never drawn or published as an element id;
// the screen returns it on Open so the caller resolves the exact item.
struct SearchItem {
    std::string key;
    std::string title;
    std::string detail;    // source/version/unavailable distinction when known
    std::string subtitle;  // compact card caption (e.g. "2025 · Movie")
    std::string posterUrl; // artwork URL for poster-grid cards
    bool isEpisode = false;
};

// Search route: a compact D-pad keyboard on the left and up to a screenful of
// matches (or recent searches when the query is empty) on the right. Matching
// is local and deterministic: normalised exact > word-prefix > substring, no
// fuzzy engine and no invented rank. Result row ids are stable across a
// refresh while their item survives.
class SearchScreen {
public:
    static constexpr std::string_view kInputKeyId = "search-input";
    static constexpr std::string_view kSpaceKeyId = "search-key-space";
    static constexpr std::string_view kBackspaceKeyId = "search-key-backspace";
    static constexpr std::string_view kClearKeyId = "search-clear";
    static constexpr std::string_view kResultsKeyId = "search-results";
    static constexpr std::string_view kVoiceKeyId = "search-voice";
    static constexpr std::string_view kClearHistoryId = "search-clear-history";
    static constexpr std::string_view kResultsListId = "search-results-list";
    static constexpr int kVisibleResults = 8;
    static constexpr int kGridCols = 8;
    static constexpr int kGridVisibleRows = 2;
    static constexpr std::size_t kMaxRecent = 8;

    struct Result {
        enum class Kind { None, Open, Back, VoiceInput };
        Kind kind = Kind::None;
        std::string key; // SearchItem key, set only on Open
    };

    explicit SearchScreen(std::vector<SearchItem> items = {}, FrameTime now = {},
                          bool nativeImeMode = false);
    void setNativeImeMode(bool on);
    bool nativeImeMode() const { return nativeImeMode_; }
    // Replaces the searchable index while keeping the focused element when it
    // survives; a focused removed result moves to its nearest neighbour.
    void refresh(std::vector<SearchItem> items, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const;
    const std::string& query() const { return entry_.value(); }
    const std::vector<std::string>& recentSearches() const { return recent_; }
    const std::string& error() const { return error_; }
    void setStatus(std::string text);
    const std::string& status() const { return status_; }

    Result handleKey(RemoteKey key, FrameTime now);
    // Committed text from a platform keyboard (LG IME): valid printable UTF-8
    // is inserted intact; invalid or oversized text is refused with a visible
    // error and the query is unchanged.
    bool commitText(std::string_view text, std::string& error);
    // Platform keyboard (LG IME) BackSpace / Return actions.
    bool eraseBackward();
    void focusResults();

private:
    struct Indexed {
        SearchItem item;
        int slot = 0;
        std::string normalizedTitle;
    };
    struct Match {
        int index = 0; // into items_
        int score = 0;
    };
    struct FocusSnapshot {
        std::string id;
        int resultPosition = -1;
        std::string resultKey;
    };

    void indexing(std::vector<SearchItem> items);
    void recomputeMatches();
    void rebuild(const std::string& preferredFocus);
    void rebuildNativeIme(const std::string& preferredFocus);
    void rememberQuery(const std::string& query);
    FocusSnapshot snapshotFocus() const;
    int matchPositionForSlot(int slot) const;
    std::string resolveFocusAfterMatchChange(const FocusSnapshot& before) const;
    Result activate(const std::string& id);
    bool queryIsEmpty() const;

    TextEntry entry_;
    std::vector<Indexed> items_;
    std::vector<Match> matches_;
    std::unordered_map<std::string, int> slotByKey_;
    int nextSlot_ = 0;
    int windowStart_ = 0;
    std::vector<std::string> recent_;
    std::string error_;
    std::string status_;
    bool nativeImeMode_ = false;

    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
