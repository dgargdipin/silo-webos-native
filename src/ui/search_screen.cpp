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
constexpr int kKeyWidth = 66;
constexpr int kKeyHeight = 58;
constexpr int kKeyGap = 10;
constexpr int kResultHeight = 66;
constexpr int kRecentHeight = 58;
// Exact width matching 10 keys + 9 gaps = 750 px so bottom action row aligns flush!
constexpr int kBoardWidth = kColumns * kKeyWidth + (kColumns - 1) * kKeyGap;
constexpr int kActionSpaceWidth = 222;
constexpr int kActionBackspaceWidth = 178;
constexpr int kActionClearWidth = 152;
constexpr int kActionResultsWidth = 168; // 222+178+152+168+30 = 750 exact!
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

bool isSeparatorCp(char32_t cp) {
    return cp == U'.' || cp == U'_' || cp == U'-' || cp == U'/';
}

bool isSpaceCp(char32_t cp) {
    return cp == U' ' || cp == U'\t' || cp == U'\n' || cp == U'\r' || cp == U'\f' ||
           cp == U'\v' || cp == 0xA0 || isSeparatorCp(cp);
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

SearchScreen::SearchScreen(std::vector<SearchItem> items, FrameTime now, bool nativeImeMode)
    : nativeImeMode_(nativeImeMode) {
    (void)now;
    indexing(std::move(items));
    recomputeMatches();
    rebuild({});
    animator_.reset(focus_.focusedId());
}

FocusPose SearchScreen::pose(std::string_view id, FrameTime now) const {
    if (theme::reducedMotion()) return FocusPose{};
    FocusPose p = animator_.pose(id, now);
    if (id == kInputKeyId) {
        // Keep the wide search capsule steady with a refined micro-scale.
        p.scale = 1.0f + (p.scale - 1.0f) * 0.15f;
        p.liftPx = 0.0f;
    }
    return p;
}

void SearchScreen::setNativeImeMode(bool on) {
    if (nativeImeMode_ == on) return;
    nativeImeMode_ = on;
    windowStart_ = 0;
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
            const std::string before = focus_.focusedId();
            const bool moved = focus_.move(root_, graph_, direction);
            if (moved) {
                animator_.retarget(focus_.focusedId(), now);
            } else if ((direction == Direction::Down || direction == Direction::Up) &&
                before.rfind(kResultPrefix, 0) == 0) {
                const int slot = parseIdNumber(before, kResultPrefix);
                const int pos = matchPositionForSlot(slot);
                const int matchCount = static_cast<int>(matches_.size());
                if (nativeImeMode_) {
                    const int row = pos / kGridCols;
                    const int totalRows = (matchCount + kGridCols - 1) / kGridCols;
                    if (direction == Direction::Down && row + 1 < totalRows) {
                        const int nextPos = std::min(pos + kGridCols, matchCount - 1);
                        rebuild(resultId(items_[matches_[nextPos].index].slot));
                        animator_.retarget(focus_.focusedId(), now);
                    } else if (direction == Direction::Up && row > 0) {
                        const int nextPos = pos - kGridCols;
                        rebuild(resultId(items_[matches_[nextPos].index].slot));
                        animator_.retarget(focus_.focusedId(), now);
                    }
                } else {
                    // Scroll the results window past the 8th item instead of clamping (F108).
                    const int nextPos = pos + (direction == Direction::Down ? 1 : -1);
                    if (pos >= 0 && nextPos >= 0 && nextPos < matchCount) {
                        rebuild(resultId(items_[matches_[nextPos].index].slot));
                        animator_.retarget(focus_.focusedId(), now);
                    }
                }
            }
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

bool SearchScreen::eraseBackward() {
    if (!entry_.eraseBackward()) return false;
    error_.clear();
    const FocusSnapshot before = snapshotFocus();
    recomputeMatches();
    rebuild(resolveFocusAfterMatchChange(before));
    return true;
}

void SearchScreen::focusResults() {
    const bool empty = queryIsEmpty();
    if (!empty) rememberQuery(entry_.value());
    std::string target = std::string(nativeImeMode_ ? kInputKeyId : kResultsKeyId);
    if (!empty && !matches_.empty())
        target = resultId(items_[matches_.front().index].slot);
    else if (empty && !recent_.empty())
        target = recentId(0);
    rebuild(target);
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
        rebuild(nativeImeMode_ ? std::string(kInputKeyId) : resolveFocusAfterMatchChange(before));
        if (nativeImeMode_) return {Result::Kind::VoiceInput, {}};
        return {};
    }
    if (id == kVoiceKeyId || id == kInputKeyId) {
        return {Result::Kind::VoiceInput, {}};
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
    if (nativeImeMode_) {
        rebuildNativeIme(preferredFocus);
        return;
    }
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
    root_.style.decoration = Decoration::Hero;
    root_.style.flow = Flow::Row;
    root_.style.padding = Insets{theme::kSafeMargin, theme::kSafeMargin, theme::kSafeMargin, 0};
    root_.style.gap = theme::kSpaceXl;
    graph_ = FocusGraph{};

    // Left: sleek Apple TV frosted search bar + aligned rounded keycaps.
    Element left;
    left.id = "search-left";
    left.style.flow = Flow::Column;
    left.style.gap = 18;
    left.style.width = AxisSize{kBoardWidth};

    Element heading = label("search-title", std::string(strings::kTopBarSearch), 52, TextRole::Title, false, 1, 60);
    heading.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 52);
    left.children.push_back(std::move(heading));

    Element scopeLabel = label("search-scope", std::string(strings::kSearchScope), 18,
                               TextRole::Caption, true, 2, 34);
    scopeLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Medium, 18, true, 2);
    scopeLabel.style.text.color = theme::textMuted();
    left.children.push_back(std::move(scopeLabel));

    Element queryRow;
    queryRow.id = "search-query-row";
    queryRow.style.flow = Flow::Row;
    queryRow.style.gap = 12;
    queryRow.style.height = AxisSize{72};
    queryRow.style.width = AxisSize{kBoardWidth};

    constexpr int kVoiceButtonWidth = 166;
    Element queryBox;
    queryBox.id = "search-query-box";
    queryBox.style.flow = Flow::Row;
    queryBox.style.width = AxisSize{kBoardWidth - kVoiceButtonWidth - 12};
    queryBox.style.height = AxisSize{72};
    queryBox.style.padding = Insets{20, 0, 20, 0};
    queryBox.style.decoration = Decoration::Glass;
    queryBox.style.background = Rgb{24, 27, 36};
    queryBox.style.opacity = 235;
    queryBox.style.radius = 18;
    queryBox.style.borderColor = Rgb{255, 255, 255};
    queryBox.style.borderAlpha = 42;
    queryBox.style.borderWidth = 1;
    Element queryLabel = label("search-query", entry_.labelText(), 32, TextRole::Heading, false, 1, 72);
    queryLabel.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Medium, 32);
    queryLabel.style.icon = IconKind::Search;
    queryLabel.style.iconSize = 24;
    queryLabel.style.iconColor = Rgb{160, 170, 190};
    queryBox.children.push_back(std::move(queryLabel));
    queryRow.children.push_back(std::move(queryBox));

    Element voiceBtn;
    voiceBtn.type = ElementType::Button;
    voiceBtn.id = std::string(kVoiceKeyId);
    voiceBtn.text = "Voice";
    voiceBtn.focusable = true;
    voiceBtn.style.centered = true;
    voiceBtn.style.radius = 18;
    voiceBtn.style.icon = IconKind::Microphone;
    voiceBtn.style.iconSize = 22;
    voiceBtn.style.background = Rgb{42, 48, 66};
    voiceBtn.style.opacity = 235;
    voiceBtn.style.borderColor = Rgb{255, 255, 255};
    voiceBtn.style.borderAlpha = 48;
    voiceBtn.style.borderWidth = 1;
    voiceBtn.style.width = AxisSize{kVoiceButtonWidth};
    voiceBtn.style.height = AxisSize{72};
    voiceBtn.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 20);
    queryRow.children.push_back(std::move(voiceBtn));

    left.children.push_back(std::move(queryRow));

    if (!error_.empty()) {
        Element errorLabel = label("search-error", error_, 22, TextRole::Body);
        errorLabel.style.text.color = theme::kDanger;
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
            key.style.centered = true;
            key.style.radius = 12;
            key.style.background = Rgb{26, 29, 38};
            key.style.opacity = 225;
            key.style.borderColor = Rgb{255, 255, 255};
            key.style.borderAlpha = 26;
            key.style.borderWidth = 1;
            key.style.width = AxisSize{kKeyWidth};
            key.style.height = AxisSize{kKeyHeight};
            key.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
            row.children.push_back(std::move(key));
            graph_.landingOrder.push_back(id);
        }
        keyboard.children.push_back(std::move(row));
    }

    const std::string actionIds[4] = {std::string(kSpaceKeyId), std::string(kBackspaceKeyId),
                                      std::string(kClearKeyId), std::string(kResultsKeyId)};
    const std::string actionText[4] = {"Space", "Delete", "Clear", "Results"};
    const IconKind actionIcons[4] = {IconKind::Space, IconKind::Backspace, IconKind::Clear,
                                     IconKind::ChevronRight};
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
        key.style.centered = true;
        key.style.radius = 12;
        key.style.icon = actionIcons[i];
        key.style.iconSize = 18;
        key.style.background = i == 3 ? Rgb{42, 48, 64} : Rgb{26, 29, 38};
        key.style.opacity = 230;
        key.style.borderColor = Rgb{255, 255, 255};
        key.style.borderAlpha = i == 3 ? 44 : 26;
        key.style.borderWidth = 1;
        key.style.width = AxisSize{actionWidth[i]};
        key.style.height = AxisSize{kKeyHeight};
        key.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
        actionRow.children.push_back(std::move(key));
        graph_.landingOrder.push_back(actionIds[i]);
    }
    keyboard.children.push_back(std::move(actionRow));
    left.children.push_back(std::move(keyboard));
    Element statusLabel = label("search-status", status_, 20, TextRole::Caption);
    statusLabel.style.text.color = theme::textMuted();
    left.children.push_back(std::move(statusLabel));
    root_.children.push_back(std::move(left));

    // Right: sleek frosted results panel
    std::vector<std::string> rightFocusIds;
    Element right;
    right.id = "search-right";
    right.style.flow = Flow::Column;
    right.style.gap = 18;
    Element rTitle = label("search-results-title",
                           std::string(empty && !recent_.empty() ? strings::kSearchRecent
                                                                 : strings::kSearchResults),
                           36, TextRole::Heading, false, 1, 60);
    rTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 36);
    right.children.push_back(std::move(rTitle));

    Element list;
    list.id = std::string(kResultsListId);
    list.style.flow = Flow::Column;
    list.style.gap = 10;
    list.style.height = AxisSize{kListHeight};
    list.style.clipChildren = true;
    if (empty) {
        if (recent_.empty()) {
            Element emptyCard;
            emptyCard.id = "search-empty-card";
            emptyCard.style.flow = Flow::Column;
            emptyCard.style.padding = Insets{32, 36, 32, 36};
            emptyCard.style.height = AxisSize{180};
            emptyCard.style.decoration = Decoration::Glass;
            emptyCard.style.background = Rgb{20, 22, 30};
            emptyCard.style.opacity = 195;
            emptyCard.style.radius = 20;
            emptyCard.style.borderColor = Rgb{255, 255, 255};
            emptyCard.style.borderAlpha = 22;
            emptyCard.style.borderWidth = 1;
            Element emptyMsg = label("search-empty", std::string(strings::kSearchEmpty), 22,
                                     TextRole::Body, true, 3, 96);
            emptyMsg.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 22, true, 3);
            emptyMsg.style.text.color = theme::textMuted();
            emptyCard.children.push_back(std::move(emptyMsg));
            list.children.push_back(std::move(emptyCard));
        } else {
            for (int i = 0; i < static_cast<int>(recent_.size()); ++i) {
                const std::string id = recentId(i);
                Element row;
                row.type = ElementType::Button;
                row.id = id;
                row.text = recent_[i];
                row.focusable = true;
                row.style.radius = 14;
                row.style.icon = IconKind::Search;
                row.style.iconSize = 18;
                row.style.background = Rgb{24, 27, 36};
                row.style.opacity = 215;
                row.style.height = AxisSize{kRecentHeight};
                row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 22);
                list.children.push_back(std::move(row));
                rightFocusIds.push_back(id);
            }
        }
    } else if (matches_.empty()) {
        Element none = label("search-empty", std::string(strings::kSearchNoMatches), 26, TextRole::Body, true, 2, 80);
        none.style.text.color = theme::textMuted();
        list.children.push_back(std::move(none));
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
            row.style.radius = 14;
            row.style.icon = IconKind::Film;
            row.style.iconSize = 20;
            row.style.background = Rgb{24, 27, 36};
            row.style.opacity = 220;
            row.style.height = AxisSize{kResultHeight};
            row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 22);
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

    // Keyboard navigation: rows clamp at their edges; Up from row 0 reaches
    // the Voice / TV Keyboard button; the permanent action row is always one
    // Down from the last character row and leads into results.
    graph_.landingOrder.push_back(std::string(kVoiceKeyId));
    {
        Neighbors vn;
        vn.down = keyRows[0][0];
        if (!rightFocusIds.empty()) vn.right = rightFocusIds.front();
        graph_.neighbors[std::string(kVoiceKeyId)] = std::move(vn);
    }
    for (int r = 0; r < kCharRowCount; ++r) {
        for (int c = 0; c < static_cast<int>(keyRows[r].size()); ++c) {
            Neighbors n;
            if (c > 0) n.left = keyRows[r][c - 1];
            if (c + 1 < static_cast<int>(keyRows[r].size())) n.right = keyRows[r][c + 1];
            if (r > 0) n.up = keyRows[r - 1][std::min(c, static_cast<int>(keyRows[r - 1].size()) - 1)];
            else n.up = std::string(kVoiceKeyId);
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

void SearchScreen::rebuildNativeIme(const std::string& preferredFocus) {
    const bool empty = queryIsEmpty();
    const int matchCount = static_cast<int>(matches_.size());
    constexpr int kPageSize = kGridCols * kGridVisibleRows;
    if (matchCount > 0) {
        int focusIndex = -1;
        if (preferredFocus.rfind(kResultPrefix, 0) == 0) {
            const int slot = parseIdNumber(preferredFocus, kResultPrefix);
            if (slot >= 0) focusIndex = matchPositionForSlot(slot);
        }
        int startRow = windowStart_ / kGridCols;
        const int totalRows = (matchCount + kGridCols - 1) / kGridCols;
        if (focusIndex >= 0) {
            const int focusRow = focusIndex / kGridCols;
            if (focusRow < startRow) startRow = focusRow;
            if (focusRow >= startRow + kGridVisibleRows)
                startRow = focusRow - kGridVisibleRows + 1;
        }
        startRow = std::clamp(startRow, 0, std::max(0, totalRows - kGridVisibleRows));
        windowStart_ = startRow * kGridCols;
    } else {
        windowStart_ = 0;
    }

    constexpr int kInnerW = 1920 - 2 * theme::kSafeMargin; // 1744 px
    constexpr int kTopGap = 14;
    constexpr int kBarH = 66;
    constexpr int kClearW = 132;
    constexpr int kCapsuleGroupW = 940;
    const int kInputW = empty ? kCapsuleGroupW : (kCapsuleGroupW - kClearW - kTopGap);
    const int kCapsulePadL = (kInnerW - kCapsuleGroupW) / 2;
    constexpr int kCardGapX = 28;
    constexpr int kCardW = (kInnerW - (kGridCols - 1) * kCardGapX) / kGridCols;
    constexpr int kPosterH = kCardW * 3 / 2;
    constexpr int kCardCaptionH = 60;
    constexpr int kCardH = kPosterH + kCardCaptionH;

    root_ = Element{};
    root_.id = "search-root";
    root_.style.decoration = Decoration::Hero;
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{theme::kSafeMargin, 48, theme::kSafeMargin, 32};
    root_.style.gap = 18;
    graph_ = FocusGraph{};

    // Top row: sleek centered 940px frosted Liquid Glass search capsule (+ Clear).
    Element topRow;
    topRow.id = "search-top-row";
    topRow.style.flow = Flow::Row;
    topRow.style.padding = Insets{kCapsulePadL, 0, 0, 0};
    topRow.style.gap = kTopGap;
    topRow.style.width = AxisSize{kInnerW};
    topRow.style.height = AxisSize{kBarH};

    Element inputBtn;
    inputBtn.type = ElementType::Button;
    inputBtn.id = std::string(kInputKeyId);
    inputBtn.text = empty ? std::string("Search movies & shows\xE2\x80\xA6") : entry_.value();
    inputBtn.focusable = true;
    inputBtn.style.padding = Insets{28, 0, 28, 0};
    inputBtn.style.decoration = Decoration::Glass;
    inputBtn.style.focusStyle = FocusStyle::LuminousGlass;
    inputBtn.style.background = Rgb{24, 28, 40};
    inputBtn.style.opacity = 215;
    inputBtn.style.radius = kBarH / 2;
    inputBtn.style.borderColor = Rgb{255, 255, 255};
    inputBtn.style.borderAlpha = 44;
    inputBtn.style.borderWidth = 1;
    inputBtn.style.width = AxisSize{kInputW};
    inputBtn.style.height = AxisSize{kBarH};
    inputBtn.style.icon = IconKind::Search;
    inputBtn.style.iconSize = 22;
    inputBtn.style.iconColor = empty ? Rgb{164, 174, 196} : Rgb{240, 244, 252};
    inputBtn.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Medium, 25);
    if (empty) inputBtn.style.text.color = theme::textMuted();
    topRow.children.push_back(std::move(inputBtn));
    graph_.landingOrder.push_back(std::string(kInputKeyId));

    if (!empty) {
        Element clearBtn;
        clearBtn.type = ElementType::Button;
        clearBtn.id = std::string(kClearKeyId);
        clearBtn.text = "Clear";
        clearBtn.focusable = true;
        clearBtn.style.centered = true;
        clearBtn.style.decoration = Decoration::Glass;
        clearBtn.style.radius = kBarH / 2;
        clearBtn.style.icon = IconKind::Clear;
        clearBtn.style.iconSize = 18;
        clearBtn.style.background = Rgb{24, 28, 38};
        clearBtn.style.opacity = 225;
        clearBtn.style.borderColor = Rgb{255, 255, 255};
        clearBtn.style.borderAlpha = 42;
        clearBtn.style.borderWidth = 1;
        clearBtn.style.width = AxisSize{kClearW};
        clearBtn.style.height = AxisSize{kBarH};
        clearBtn.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
        topRow.children.push_back(std::move(clearBtn));
        graph_.landingOrder.push_back(std::string(kClearKeyId));
    }

    root_.children.push_back(std::move(topRow));

    // Compact status / feedback line (only shown when informative).
    std::string statusLine;
    if (!error_.empty()) {
        statusLine = error_;
    } else if (!status_.empty()) {
        statusLine = status_;
    } else if (!empty && matchCount > 0) {
        const int shownEnd = std::min(matchCount, windowStart_ + kPageSize);
        statusLine = std::to_string(matchCount) + (matchCount == 1 ? " result" : " results");
        if (matchCount > kPageSize) {
            statusLine += "  \xC2\xB7  showing " + std::to_string(windowStart_ + 1) + "\xE2\x80\x93" +
                          std::to_string(shownEnd);
        }
    }
    if (!statusLine.empty()) {
        Element statusLabel = label("search-status", statusLine, 19, TextRole::Caption, false, 1, 26);
        statusLabel.style.text.color = error_.empty() ? theme::textMuted() : theme::kDanger;
        root_.children.push_back(std::move(statusLabel));
    }

    // Full-width results / Explore area (Row 1 sits above LG's keyboard).
    Element list;
    list.id = std::string(kResultsListId);
    list.style.flow = Flow::Column;
    list.style.gap = 18;
    list.style.width = AxisSize{kInnerW};

    std::vector<std::vector<std::string>> gridRows;
    auto appendPosterGrid = [&](const std::vector<int>& indices, int startIdx, int countLimit) {
        const int end = std::min<int>(static_cast<int>(indices.size()), startIdx + countLimit);
        for (int rowStart = startIdx; rowStart < end; rowStart += kGridCols) {
            Element row;
            row.id = "search-grid-row-" + std::to_string((rowStart - startIdx) / kGridCols);
            row.style.flow = Flow::Row;
            row.style.gap = kCardGapX;
            row.style.height = AxisSize{kCardH};
            std::vector<std::string> rowIds;
            const int rowEnd = std::min(end, rowStart + kGridCols);
            for (int i = rowStart; i < rowEnd; ++i) {
                const Indexed& indexed = items_[indices[i]];
                const std::string id = resultId(indexed.slot);

                Element col;
                col.id = id + "-col";
                col.style.flow = Flow::Column;
                col.style.width = AxisSize{kCardW};
                col.style.height = AxisSize{kCardH};
                col.style.gap = 6;

                Element card;
                card.type = ElementType::Button;
                card.id = id;
                card.text = indexed.item.posterUrl.empty() ? indexed.item.title : std::string();
                card.focusable = true;
                card.style.width = AxisSize{kCardW};
                card.style.height = AxisSize{kPosterH};
                card.style.radius = 16;
                card.style.background = Rgb{24, 27, 36};
                card.style.opacity = 235;
                card.style.borderColor = Rgb{255, 255, 255};
                card.style.borderAlpha = 26;
                card.style.borderWidth = 1;
                if (!indexed.item.posterUrl.empty()) {
                    card.style.decoration = Decoration::Cover;
                    card.style.artwork = indexed.item.posterUrl;
                    card.style.text.hidden = true;
                } else {
                    card.style.centered = true;
                    card.style.padding = Insets{16, 16, 16, 16};
                    card.style.icon = IconKind::Film;
                    card.style.iconSize = 26;
                    card.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold,
                                                           20, true, 3);
                }
                col.children.push_back(std::move(card));

                Element titleLbl = label(id + "-title", indexed.item.title, 19, TextRole::Control,
                                         false, 1, 26);
                titleLbl.style.width = AxisSize{kCardW};
                titleLbl.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
                col.children.push_back(std::move(titleLbl));

                const std::string sub = !indexed.item.subtitle.empty()
                                            ? indexed.item.subtitle
                                            : indexed.item.detail;
                Element subLbl = label(id + "-sub", sub, 15, TextRole::Caption, false, 1, 22);
                subLbl.style.width = AxisSize{kCardW};
                subLbl.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Medium, 17);
                subLbl.style.text.color = theme::textMuted();
                col.children.push_back(std::move(subLbl));

                row.children.push_back(std::move(col));
                rowIds.push_back(id);
                graph_.landingOrder.push_back(id);
            }
            list.children.push_back(std::move(row));
            gridRows.push_back(std::move(rowIds));
        }
    };

    if (empty) {
        if (!recent_.empty()) {
            Element rTitle = label("search-results-title", std::string(strings::kSearchRecent),
                                   24, TextRole::Heading, false, 1, 32);
            rTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 24);
            list.children.push_back(std::move(rTitle));

            const int recentCount = std::min<int>(static_cast<int>(recent_.size()), 5);
            Element chipRow;
            chipRow.id = "search-recent-row";
            chipRow.style.flow = Flow::Row;
            chipRow.style.gap = 14;
            chipRow.style.height = AxisSize{48};
            std::vector<std::string> rowIds;
            for (int i = 0; i < recentCount; ++i) {
                const std::string id = recentId(i);
                Element chip;
                chip.type = ElementType::Button;
                chip.id = id;
                chip.text = recent_[i];
                chip.focusable = true;
                chip.style.radius = 24;
                chip.style.icon = IconKind::Search;
                chip.style.iconSize = 16;
                chip.style.background = Rgb{28, 32, 44};
                chip.style.opacity = 225;
                chip.style.borderColor = Rgb{255, 255, 255};
                chip.style.borderAlpha = 32;
                chip.style.borderWidth = 1;
                chip.style.padding = Insets{18, 0, 18, 0};
                chip.style.width = AxisSize{260};
                chip.style.height = AxisSize{48};
                chip.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 18);
                chipRow.children.push_back(std::move(chip));
                rowIds.push_back(id);
                graph_.landingOrder.push_back(id);
            }
            Element clearHist;
            clearHist.type = ElementType::Button;
            clearHist.id = std::string(kClearHistoryId);
            clearHist.text = std::string(strings::kSearchClearHistory);
            clearHist.focusable = true;
            clearHist.style.centered = true;
            clearHist.style.radius = 24;
            clearHist.style.background = Rgb{24, 27, 36};
            clearHist.style.opacity = 200;
            clearHist.style.borderColor = Rgb{255, 255, 255};
            clearHist.style.borderAlpha = 24;
            clearHist.style.borderWidth = 1;
            clearHist.style.width = AxisSize{190};
            clearHist.style.height = AxisSize{48};
            clearHist.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 17);
            clearHist.style.text.color = theme::textMuted();
            chipRow.children.push_back(std::move(clearHist));
            rowIds.push_back(std::string(kClearHistoryId));
            graph_.landingOrder.push_back(std::string(kClearHistoryId));
            list.children.push_back(std::move(chipRow));
            gridRows.push_back(std::move(rowIds));
        }

        // Populate a lush Apple TV-style "Explore" 2:3 poster grid from cached
        // movies & series (exclude 16:9 TV episode stills so posters never crop faces).
        std::vector<int> explore;
        explore.reserve(items_.size());
        for (int i = 0; i < static_cast<int>(items_.size()); ++i)
            if (!items_[i].item.posterUrl.empty() && !items_[i].item.isEpisode)
                explore.push_back(i);
        if (explore.empty()) {
            for (int i = 0; i < static_cast<int>(items_.size()); ++i)
                if (!items_[i].item.posterUrl.empty()) explore.push_back(i);
        }
        if (explore.empty()) {
            for (int i = 0; i < static_cast<int>(items_.size()); ++i) explore.push_back(i);
        }
        if (!explore.empty()) {
            Element eTitle = label("search-explore-title", "Explore", 26, TextRole::Heading,
                                   false, 1, 34);
            eTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 26);
            list.children.push_back(std::move(eTitle));
            const int maxExplore = recent_.empty() ? (kGridCols * kGridVisibleRows) : kGridCols;
            appendPosterGrid(explore, 0, maxExplore);
        } else if (recent_.empty()) {
            Element emptyCard;
            emptyCard.id = "search-empty-card";
            emptyCard.style.flow = Flow::Column;
            emptyCard.style.padding = Insets{36, 36, 36, 36};
            emptyCard.style.height = AxisSize{140};
            emptyCard.style.decoration = Decoration::Glass;
            emptyCard.style.background = Rgb{20, 22, 30};
            emptyCard.style.opacity = 195;
            emptyCard.style.radius = 20;
            emptyCard.style.borderColor = Rgb{255, 255, 255};
            emptyCard.style.borderAlpha = 22;
            emptyCard.style.borderWidth = 1;
            Element emptyMsg = label(
                "search-empty",
                "Speak into your Magic Remote or type using the LG TV keyboard.",
                24, TextRole::Body, true, 2, 64);
            emptyMsg.style.text.color = theme::textMuted();
            emptyCard.children.push_back(std::move(emptyMsg));
            list.children.push_back(std::move(emptyCard));
        }
    } else if (matches_.empty()) {
        Element noneCard;
        noneCard.id = "search-empty-card";
        noneCard.style.flow = Flow::Column;
        noneCard.style.padding = Insets{36, 36, 36, 36};
        noneCard.style.height = AxisSize{140};
        noneCard.style.decoration = Decoration::Glass;
        noneCard.style.background = Rgb{20, 22, 30};
        noneCard.style.opacity = 195;
        noneCard.style.radius = 20;
        Element none = label("search-empty", std::string(strings::kSearchNoMatches), 26,
                             TextRole::Body, true, 2, 60);
        none.style.text.color = theme::textMuted();
        noneCard.children.push_back(std::move(none));
        list.children.push_back(std::move(noneCard));
    } else {
        std::vector<int> matchedIndices;
        matchedIndices.reserve(matches_.size());
        for (const Match& m : matches_) matchedIndices.push_back(m.index);
        appendPosterGrid(matchedIndices, windowStart_, kPageSize);
    }
    root_.children.push_back(std::move(list));

    // Focus graph for top bar <-> full-width poster grid.
    std::vector<std::string> topIds = {std::string(kInputKeyId)};
    if (!empty) topIds.push_back(std::string(kClearKeyId));
    for (std::size_t i = 0; i < topIds.size(); ++i) {
        Neighbors n;
        if (i > 0) n.left = topIds[i - 1];
        if (i + 1 < topIds.size()) n.right = topIds[i + 1];
        if (!gridRows.empty() && !gridRows[0].empty()) {
            const int targetCol =
                i == 0 ? 0 : static_cast<int>(gridRows[0].size()) - 1;
            n.down = gridRows[0][targetCol];
        }
        graph_.neighbors[topIds[i]] = std::move(n);
    }
    for (int r = 0; r < static_cast<int>(gridRows.size()); ++r) {
        const auto& row = gridRows[r];
        for (int c = 0; c < static_cast<int>(row.size()); ++c) {
            Neighbors n;
            if (c > 0) n.left = row[c - 1];
            if (c + 1 < static_cast<int>(row.size())) n.right = row[c + 1];
            if (r > 0) {
                const auto& prev = gridRows[r - 1];
                n.up = prev[std::min(c, static_cast<int>(prev.size()) - 1)];
            } else if (windowStart_ == 0) {
                n.up = (!empty && c >= 5) ? topIds[1] : topIds[0];
            }
            if (r + 1 < static_cast<int>(gridRows.size())) {
                const auto& next = gridRows[r + 1];
                n.down = next[std::min(c, static_cast<int>(next.size()) - 1)];
            }
            graph_.neighbors[row[c]] = std::move(n);
        }
    }

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, preferredFocus);
}

} // namespace ui
