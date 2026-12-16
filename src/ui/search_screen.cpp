#include "ui/search_screen.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <string_view>

#include "ui/layout.hpp"
#include "ui/strings.hpp"
#include "ui/text_layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kCharRowCount = 4;
constexpr int kColumns = 10;
constexpr int kKeyWidth = 64;
constexpr int kKeyHeight = 56;
constexpr int kKeyGap = 8;
constexpr int kResultHeight = 64;
constexpr int kRecentHeight = 56;
constexpr int kActionSpaceWidth = 208;
constexpr int kActionBackspaceWidth = 160;
constexpr int kActionClearWidth = 144;
constexpr int kActionResultsWidth = 144;
constexpr int kBoardWidth = kColumns * kKeyWidth + (kColumns - 1) * kKeyGap;
constexpr int kListHeight =
    SearchScreen::kVisibleResults * kResultHeight + (SearchScreen::kVisibleResults - 1) * kKeyGap;

constexpr std::string_view kKeyPrefix = "search-key-";
constexpr std::string_view kResultPrefix = "search-result-";
constexpr std::string_view kRecentPrefix = "search-recent-";

// Compact keyboard vocabulary: letters, digits and the punctuation search
// titles commonly contain. Space/Backspace/Clear/Results are permanent keys
// outside these rows; platform-keyboard commits cover the rest.
constexpr std::string_view kCharRows[kCharRowCount] = {
    "abcdefghij", "klmnopqrst", "uvwxyz0123", "456789-.'_"};

// Maps a character row column to the action row key beneath it.
constexpr int kActionColumn[kColumns] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3};
constexpr int kActionUpColumn[4] = {0, 3, 6, 9};

std::string keyId(char c) { return std::string(kKeyPrefix) + c; }
std::string resultId(int slot) { return std::string(kResultPrefix) + std::to_string(slot); }
std::string recentId(int index) { return std::string(kRecentPrefix) + std::to_string(index); }

int parseIdNumber(std::string_view id, std::string_view prefix) {
    if (id.rfind(prefix, 0) != 0) return -1;
    const char* first = id.data() + prefix.size();
    const char* last = id.data() + id.size();
    int value = -1;
    const auto [end, error] = std::from_chars(first, last, value);
    return error == std::errc{} && end == last ? value : -1;
}

Element label(std::string id, std::string text, int basePx, TextRole role = TextRole::Body,
              bool wrap = false, int maxLines = 1, int boxBase = 0) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    const int box = boxBase > 0 ? boxBase : basePx;
    e.style.height = AxisSize{theme::typeScale(box)};
    e.style.text = theme::roleStyle(role, basePx, wrap, maxLines);
    return e;
}

void appendUtf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool isSpaceCp(char32_t cp) {
    return cp == U' ' || cp == U'\t' || cp == U'\n' || cp == U'\r' || cp == U'\f' ||
           cp == U'\v' || cp == 0xA0;
}

// Case/diacritic folding for the Latin ranges the existing UTF-8 decoder can
// see: ASCII case, Latin-1 Supplement and Latin Extended-A letters, and
// combining marks. Other scripts pass through unchanged (no ICU here).
void appendFolded(std::string& out, char32_t cp) {
    if (cp >= 0x300 && cp <= 0x36F) return; // combining diacritics
    if (isSpaceCp(cp)) {
        if (!out.empty() && out.back() != ' ') out += ' ';
        return;
    }
    if (cp >= U'A' && cp <= U'Z') {
        out += static_cast<char>(cp - U'A' + U'a');
        return;
    }
    if (cp < 0x80) {
        if (cp >= 0x20 && cp != 0x7F) out += static_cast<char>(cp);
        return;
    }
    if (cp >= 0xC0 && cp <= 0xFF) {
        switch (cp) {
            case 0xC6: case 0xE6: out += "ae"; return;
            case 0xD0: case 0xF0: out += 'd'; return;
            case 0xD8: case 0xF8: out += 'o'; return;
            case 0xDE: case 0xFE: out += "th"; return;
            case 0xDF: out += "ss"; return;
            case 0xD7: case 0xF7: out += ' '; return; // multiplication/division sign
            default: break;
        }
        char base = 0;
        if (cp >= 0xC0 && cp <= 0xC5) base = 'a';
        else if (cp == 0xC7) base = 'c';
        else if (cp >= 0xC8 && cp <= 0xCB) base = 'e';
        else if (cp >= 0xCC && cp <= 0xCF) base = 'i';
        else if (cp == 0xD1) base = 'n';
        else if (cp >= 0xD2 && cp <= 0xD6) base = 'o';
        else if (cp >= 0xD9 && cp <= 0xDC) base = 'u';
        else if (cp == 0xDD) base = 'y';
        else if (cp >= 0xE0 && cp <= 0xE5) base = 'a';
        else if (cp == 0xE7) base = 'c';
        else if (cp >= 0xE8 && cp <= 0xEB) base = 'e';
        else if (cp >= 0xEC && cp <= 0xEF) base = 'i';
        else if (cp == 0xF1) base = 'n';
        else if (cp >= 0xF2 && cp <= 0xF6) base = 'o';
        else if (cp >= 0xF9 && cp <= 0xFC) base = 'u';
        else if (cp == 0xFD || cp == 0xFF) base = 'y';
        if (base != 0) {
            out += base;
            return;
        }
    }
    if (cp >= 0x100 && cp <= 0x17F) { // Latin Extended-A
        if (cp <= 0x105) out += 'a';
        else if (cp <= 0x10D) out += 'c';
        else if (cp <= 0x111) out += 'd';
        else if (cp <= 0x11B) out += 'e';
        else if (cp <= 0x123) out += 'g';
        else if (cp <= 0x131) out += 'i';
        else if (cp <= 0x135) out += 'j';
        else if (cp <= 0x138) out += 'k';
        else if (cp <= 0x142) out += 'l';
        else if (cp <= 0x14B) out += 'n';
        else if (cp <= 0x151) out += 'o';
        else if (cp <= 0x153) out += "oe";
        else if (cp <= 0x159) out += 'r';
        else if (cp <= 0x161) out += 's';
        else if (cp <= 0x167) out += 't';
        else if (cp <= 0x173) out += 'u';
        else if (cp <= 0x175) out += 'w';
        else if (cp <= 0x178) out += 'y';
        else if (cp <= 0x17E) out += 'z';
        else out += 's'; // long s
        return;
    }
    appendUtf8(out, cp);
}

std::string normalizeText(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char32_t cp : decodeUtf8(text)) appendFolded(out, cp);
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool wordPrefixMatch(const std::string& title, const std::string& query) {
    if (query.empty()) return false;
    std::size_t pos = 0;
    while ((pos = title.find(query, pos)) != std::string::npos) {
        bool boundary = pos == 0;
        if (!boundary) {
            const auto prev = static_cast<unsigned char>(title[pos - 1]);
            boundary = !(std::isalnum(prev) != 0 || prev >= 0x80);
        }
        if (boundary) return true;
        ++pos;
    }
    return false;
}

int scoreTitle(const std::string& title, const std::string& query) {
    if (query.empty() || title.empty()) return 0;
    if (title == query) return 3;
    if (wordPrefixMatch(title, query)) return 2;
    if (title.find(query) != std::string::npos) return 1;
    return 0;
}

} // namespace

SearchScreen::SearchScreen(std::vector<SearchItem> items, FrameTime now) {
    (void)now;
    indexing(std::move(items));
    recomputeMatches();
    rebuild({});
}

void SearchScreen::indexing(std::vector<SearchItem> items) {
    std::unordered_map<std::string, int> nextSlots;
    std::vector<Indexed> indexed;
    indexed.reserve(items.size());
    for (SearchItem& item : items) {
        if (nextSlots.count(item.key) != 0) continue; // one element id per key
        const auto existing = slotByKey_.find(item.key);
        const int slot = existing != slotByKey_.end() ? existing->second : nextSlot_++;
        nextSlots[item.key] = slot;
        Indexed entry;
        entry.slot = slot;
        entry.normalizedTitle = normalizeText(item.title);
        entry.item = std::move(item);
        indexed.push_back(std::move(entry));
    }
    items_ = std::move(indexed);
    slotByKey_ = std::move(nextSlots);
}

bool SearchScreen::queryIsEmpty() const { return normalizeText(entry_.value()).empty(); }

void SearchScreen::recomputeMatches() {
    matches_.clear();
    const std::string query = normalizeText(entry_.value());
    if (query.empty()) return;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        const int score = scoreTitle(items_[i].normalizedTitle, query);
        if (score > 0) matches_.push_back(Match{i, score});
    }
    std::sort(matches_.begin(), matches_.end(), [this](const Match& a, const Match& b) {
        if (a.score != b.score) return a.score > b.score;
        return items_[a.index].slot < items_[b.index].slot;
    });
}

int SearchScreen::matchPositionForSlot(int slot) const {
    for (int i = 0; i < static_cast<int>(matches_.size()); ++i)
        if (items_[matches_[i].index].slot == slot) return i;
    return -1;
}

SearchScreen::FocusSnapshot SearchScreen::snapshotFocus() const {
    FocusSnapshot snapshot;
    snapshot.id = focus_.focusedId();
    if (snapshot.id.rfind(kResultPrefix, 0) != 0) return snapshot;
    const int slot = parseIdNumber(snapshot.id, kResultPrefix);
    if (slot < 0) return snapshot;
    snapshot.resultPosition = matchPositionForSlot(slot);
    for (const Indexed& entry : items_)
        if (entry.slot == slot) {
            snapshot.resultKey = entry.item.key;
            break;
        }
    return snapshot;
}

std::string SearchScreen::resolveFocusAfterMatchChange(const FocusSnapshot& before) const {
    if (before.id.rfind(kResultPrefix, 0) != 0) return before.id;
    if (!before.resultKey.empty()) {
        const auto it = slotByKey_.find(before.resultKey);
        if (it != slotByKey_.end() && matchPositionForSlot(it->second) >= 0)
            return resultId(it->second);
    }
    if (matches_.empty()) return {}; // no surviving result: fall back to the keyboard
    const int index = std::clamp(before.resultPosition < 0 ? 0 : before.resultPosition, 0,
                                 static_cast<int>(matches_.size()) - 1);
    return resultId(items_[matches_[index].index].slot);
}

void SearchScreen::rememberQuery(const std::string& query) {
    if (normalizeText(query).empty()) return;
    const auto it = std::find(recent_.begin(), recent_.end(), query);
    if (it != recent_.end()) recent_.erase(it);
    recent_.insert(recent_.begin(), query);
    if (recent_.size() > kMaxRecent) recent_.resize(kMaxRecent);
}

void SearchScreen::refresh(std::vector<SearchItem> items, FrameTime now) {
    (void)now;
    const FocusSnapshot before = snapshotFocus();
    indexing(std::move(items));
    recomputeMatches();
    rebuild(resolveFocusAfterMatchChange(before));
}

void SearchScreen::setStatus(std::string text) {
    status_ = std::move(text);
    if (Element* e = findElement(root_, "search-status")) e->text = status_;
}

SearchScreen::Result SearchScreen::handleKey(RemoteKey key, FrameTime now) {
    (void)now;
    switch (key) {
        case RemoteKey::Back:
            return {Result::Kind::Back, {}};
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            const Direction direction = key == RemoteKey::Up      ? Direction::Up
                                        : key == RemoteKey::Down  ? Direction::Down
                                        : key == RemoteKey::Left  ? Direction::Left
                                                                  : Direction::Right;
            focus_.move(root_, graph_, direction);
            return {};
        }
        case RemoteKey::Enter:
            return activate(focus_.focusedId());
        case RemoteKey::LongPress:
            return {};
    }
    return {};
}

bool SearchScreen::commitText(std::string_view text, std::string& error) {
    std::string reason;
    if (!entry_.commitUtf8(text, reason)) {
        error = reason;
        error_ = reason;
        rebuild(focus_.focusedId());
        return false;
    }
    error.clear();
    error_.clear();
    const FocusSnapshot before = snapshotFocus();
    recomputeMatches();
    rebuild(resolveFocusAfterMatchChange(before));
    return true;
}

SearchScreen::Result SearchScreen::activate(const std::string& id) {
    if (id.rfind(kKeyPrefix, 0) == 0 && id.size() == kKeyPrefix.size() + 1) {
        if (entry_.insertChar(id.back())) {
            error_.clear();
            const FocusSnapshot before = snapshotFocus();
            recomputeMatches();
            rebuild(resolveFocusAfterMatchChange(before));
        }
        return {};
    }
    if (id == kSpaceKeyId) {
        if (entry_.insertChar(' ')) {
            error_.clear();
            const FocusSnapshot before = snapshotFocus();
            recomputeMatches();
            rebuild(resolveFocusAfterMatchChange(before));
        }
        return {};
    }
    if (id == kBackspaceKeyId) {
        if (entry_.eraseBackward()) {
            error_.clear();
            const FocusSnapshot before = snapshotFocus();
            recomputeMatches();
            rebuild(resolveFocusAfterMatchChange(before));
        }
        return {};
    }
    if (id == kClearKeyId) {
        entry_ = TextEntry{};
        error_.clear();
        const FocusSnapshot before = snapshotFocus();
        recomputeMatches();
        rebuild(resolveFocusAfterMatchChange(before));
        return {};
    }
    if (id == kResultsKeyId) {
        const bool empty = queryIsEmpty();
        if (!empty) rememberQuery(entry_.value());
        std::string target = id;
        if (!empty && !matches_.empty())
            target = resultId(items_[matches_.front().index].slot);
        else if (empty && !recent_.empty())
            target = recentId(0);
        rebuild(target);
        return {};
    }
    if (id == kClearHistoryId) {
        recent_.clear();
        rebuild({});
        return {};
    }
    if (id.rfind(kResultPrefix, 0) == 0) {
        const int slot = parseIdNumber(id, kResultPrefix);
        for (const Indexed& entry : items_) {
            if (entry.slot != slot) continue;
            rememberQuery(entry_.value());
            return {Result::Kind::Open, entry.item.key};
        }
        return {};
    }
    if (id.rfind(kRecentPrefix, 0) == 0) {
        const int index = parseIdNumber(id, kRecentPrefix);
        if (index < 0 || index >= static_cast<int>(recent_.size())) return {};
        const std::string chosen = recent_[index];
        entry_ = TextEntry(chosen);
        error_.clear();
        rememberQuery(chosen);
        recomputeMatches();
        std::string target;
        if (!matches_.empty()) target = resultId(items_[matches_.front().index].slot);
        rebuild(target);
        return {};
    }
    return {};
}

void SearchScreen::rebuild(const std::string& preferredFocus) {
    const bool empty = queryIsEmpty();
    const int matchCount = static_cast<int>(matches_.size());
    if (matchCount > 0) {
        int focusIndex = -1;
        if (preferredFocus.rfind(kResultPrefix, 0) == 0) {
            const int slot = parseIdNumber(preferredFocus, kResultPrefix);
            if (slot >= 0) focusIndex = matchPositionForSlot(slot);
        }
        if (focusIndex >= 0) {
            if (focusIndex < windowStart_) windowStart_ = focusIndex;
            if (focusIndex >= windowStart_ + kVisibleResults)
                windowStart_ = focusIndex - kVisibleResults + 1;
        }
        windowStart_ = std::clamp(windowStart_, 0, std::max(0, matchCount - kVisibleResults));
    } else {
        windowStart_ = 0;
    }

    root_ = Element{};
    root_.id = "search-root";
    root_.style.flow = Flow::Row;
    root_.style.padding = Insets{theme::kSafeMargin, theme::kSafeMargin, theme::kSafeMargin, 0};
    root_.style.gap = theme::kSpaceXl;
    graph_ = FocusGraph{};

    // Left: compact keyboard plus the permanent action keys.
    Element left;
    left.id = "search-left";
    left.style.flow = Flow::Column;
    left.style.gap = theme::kSpaceMd;
    left.style.width = AxisSize{kBoardWidth};
    left.children.push_back(label("search-title", std::string(strings::kTopBarSearch), 48, TextRole::Heading));
    Element scopeLabel = label("search-scope", std::string(strings::kSearchScope), 20,
                               TextRole::Caption, true, 2, 44);
    scopeLabel.style.text.color = theme::textMuted();
    left.children.push_back(std::move(scopeLabel));
    left.children.push_back(label("search-query", entry_.labelText(), 44, TextRole::Heading));
    if (!error_.empty()) {
        Element errorLabel = label("search-error", error_, 24, TextRole::Body);
        errorLabel.style.text.color = theme::textMuted();
        left.children.push_back(std::move(errorLabel));
    }

    Element keyboard;
    keyboard.id = "search-keyboard";
    keyboard.style.flow = Flow::Column;
    keyboard.style.gap = kKeyGap;
    const int keyboardRows = kCharRowCount + 1;
    keyboard.style.height =
        AxisSize{keyboardRows * kKeyHeight + (keyboardRows - 1) * kKeyGap};

    std::vector<std::string> keyRows[kCharRowCount];
    for (int r = 0; r < kCharRowCount; ++r) {
        Element row;
        row.id = "search-key-row-" + std::to_string(r);
        row.style.flow = Flow::Row;
        row.style.gap = kKeyGap;
        row.style.height = AxisSize{kKeyHeight};
        for (char c : kCharRows[r]) {
            const std::string id = keyId(c);
            keyRows[r].push_back(id);
            Element key;
            key.type = ElementType::Button;
            key.id = id;
            key.text = std::string(1, c);
            key.focusable = true;
            key.style.width = AxisSize{kKeyWidth};
            key.style.height = AxisSize{kKeyHeight};
            key.style.text = theme::roleStyle(TextRole::Control, 24);
            row.children.push_back(std::move(key));
            graph_.landingOrder.push_back(id);
        }
        keyboard.children.push_back(std::move(row));
    }

    const std::string actionIds[4] = {std::string(kSpaceKeyId), std::string(kBackspaceKeyId),
                                      std::string(kClearKeyId), std::string(kResultsKeyId)};
    const std::string actionText[4] = {"Space", "Backspace", "Clear", "Results"};
    const int actionWidth[4] = {kActionSpaceWidth, kActionBackspaceWidth, kActionClearWidth,
                                kActionResultsWidth};
    Element actionRow;
    actionRow.id = "search-action-row";
    actionRow.style.flow = Flow::Row;
    actionRow.style.gap = kKeyGap;
    actionRow.style.height = AxisSize{kKeyHeight};
    for (int i = 0; i < 4; ++i) {
        Element key;
        key.type = ElementType::Button;
        key.id = actionIds[i];
        key.text = actionText[i];
        key.focusable = true;
        key.style.width = AxisSize{actionWidth[i]};
        key.style.height = AxisSize{kKeyHeight};
        key.style.text = theme::roleStyle(TextRole::Control, 20);
        actionRow.children.push_back(std::move(key));
        graph_.landingOrder.push_back(actionIds[i]);
    }
    keyboard.children.push_back(std::move(actionRow));
    left.children.push_back(std::move(keyboard));
    Element statusLabel = label("search-status", status_, 24, TextRole::Body);
    statusLabel.style.text.color = theme::textMuted();
    left.children.push_back(std::move(statusLabel));
    root_.children.push_back(std::move(left));

    // Right: up to a screenful of matches, or recent searches when empty.
    std::vector<std::string> rightFocusIds;
    Element right;
    right.id = "search-right";
    right.style.flow = Flow::Column;
    right.style.gap = theme::kSpaceMd;
    right.children.push_back(label("search-results-title",
                                   std::string(empty && !recent_.empty() ? strings::kSearchRecent
                                                                         : strings::kSearchResults),
                                   48, TextRole::Heading));

    Element list;
    list.id = std::string(kResultsListId);
    list.style.flow = Flow::Column;
    list.style.gap = kKeyGap;
    list.style.height = AxisSize{kListHeight};
    list.style.clipChildren = true;
    if (empty) {
        if (recent_.empty()) {
            list.children.push_back(label("search-empty", std::string(strings::kSearchEmpty), 28,
                                          TextRole::Body, true, 4, 160));
        } else {
            for (int i = 0; i < static_cast<int>(recent_.size()); ++i) {
                const std::string id = recentId(i);
                Element row;
                row.type = ElementType::Button;
                row.id = id;
                row.text = recent_[i];
                row.focusable = true;
                row.style.height = AxisSize{kRecentHeight};
                row.style.text = theme::roleStyle(TextRole::Control, 24);
                list.children.push_back(std::move(row));
                rightFocusIds.push_back(id);
            }
        }
    } else if (matches_.empty()) {
        list.children.push_back(label("search-empty", std::string(strings::kSearchNoMatches), 28, TextRole::Body, true, 2, 80));
    } else {
        const int end = std::min(matchCount, windowStart_ + kVisibleResults);
        for (int i = windowStart_; i < end; ++i) {
            const Indexed& indexed = items_[matches_[i].index];
            const std::string id = resultId(indexed.slot);
            std::string text = indexed.item.title;
            if (!indexed.item.detail.empty()) {
                if (!text.empty()) text += " - ";
                text += indexed.item.detail;
            }
            Element row;
            row.type = ElementType::Button;
            row.id = id;
            row.text = std::move(text);
            row.focusable = true;
            row.style.height = AxisSize{kResultHeight};
            row.style.text = theme::roleStyle(TextRole::Control, 24);
            list.children.push_back(std::move(row));
            rightFocusIds.push_back(id);
        }
    }
    right.children.push_back(std::move(list));

    if (empty && !recent_.empty()) {
        Element clearHistory;
        clearHistory.type = ElementType::Button;
        clearHistory.id = std::string(kClearHistoryId);
        clearHistory.text = std::string(strings::kSearchClearHistory);
        clearHistory.focusable = true;
        clearHistory.style.width = AxisSize{240};
        clearHistory.style.height = AxisSize{kRecentHeight};
        clearHistory.style.text = theme::roleStyle(TextRole::Control, 24);
        right.children.push_back(std::move(clearHistory));
        rightFocusIds.push_back(std::string(kClearHistoryId));
    }
    root_.children.push_back(std::move(right));

    // Keyboard navigation: rows clamp at their edges; the permanent action row
    // is always one Down from the last character row and leads into results.
    for (int r = 0; r < kCharRowCount; ++r) {
        for (int c = 0; c < static_cast<int>(keyRows[r].size()); ++c) {
            Neighbors n;
            if (c > 0) n.left = keyRows[r][c - 1];
            if (c + 1 < static_cast<int>(keyRows[r].size())) n.right = keyRows[r][c + 1];
            if (r > 0) n.up = keyRows[r - 1][std::min(c, static_cast<int>(keyRows[r - 1].size()) - 1)];
            if (r + 1 < kCharRowCount)
                n.down = keyRows[r + 1][std::min(c, static_cast<int>(keyRows[r + 1].size()) - 1)];
            else
                n.down = actionIds[kActionColumn[std::min(c, kColumns - 1)]];
            graph_.neighbors[keyRows[r][c]] = std::move(n);
        }
    }
    for (int i = 0; i < 4; ++i) {
        Neighbors n;
        if (i > 0) n.left = actionIds[i - 1];
        if (i + 1 < 4) n.right = actionIds[i + 1];
        n.up = keyRows[kCharRowCount - 1][kActionUpColumn[i]];
        if (!rightFocusIds.empty()) n.down = rightFocusIds.front();
        graph_.neighbors[actionIds[i]] = std::move(n);
    }
    for (int i = 0; i < static_cast<int>(rightFocusIds.size()); ++i) {
        Neighbors n;
        n.left = std::string(kResultsKeyId);
        n.up = i == 0 ? std::string(kResultsKeyId) : rightFocusIds[i - 1];
        if (i + 1 < static_cast<int>(rightFocusIds.size())) n.down = rightFocusIds[i + 1];
        graph_.neighbors[rightFocusIds[i]] = std::move(n);
    }

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, preferredFocus);
}

} // namespace ui
