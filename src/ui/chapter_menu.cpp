#include "ui/chapter_menu.hpp"

#include <algorithm>
#include <cstdio>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 56;
constexpr int kRowGap = 6;
// Rows scroll under a fixed-height window, so a long list never grows the
// overlay past the panel.
constexpr int kListHeight =
    ChapterMenu::kVisibleRows * kRowHeight + (ChapterMenu::kVisibleRows - 1) * kRowGap;
constexpr const char kRowPrefix[] = "chapter-menu-row-";
constexpr std::string_view kListId = "chapter-menu-list";

std::string rowId(int index) { return std::string(kRowPrefix) + std::to_string(index); }

// Row ids are rewritten in place, so the slot keeps its string buffer instead
// of allocating a new id per key.
void assignRowId(std::string& target, int index) {
    char buffer[32];
    const int written = std::snprintf(buffer, sizeof buffer, "%s%d", kRowPrefix, index);
    target.assign(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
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

} // namespace

ChapterMenu::ChapterMenu(const player::ChapterNavigation& chapters, int currentIndex)
    : entries_(chapters.entries()), currentIndex_(currentIndex) {
    const int count = static_cast<int>(entries_.size());
    // Land on the chapter being watched; a position before the first chapter,
    // or no chapter at all, starts at the top.
    const int landing = currentIndex_ >= 0 && currentIndex_ < count ? currentIndex_ : 0;
    placeWindow(landing);
    build();
    focus_.restore(root_, graph_, rowId(landing));
    animator_.reset(focus_.focusedId());
}

int ChapterMenu::focusedIndex() const {
    const std::string& id = focus_.focusedId();
    const std::size_t prefix = std::string_view(kRowPrefix).size();
    if (id.rfind(kRowPrefix, 0) != 0 || id.size() <= prefix) return -1;
    // Parsed digit by digit: a scroll reads this on every key and must not
    // allocate a substring to answer it.
    int index = 0;
    for (std::size_t i = prefix; i < id.size(); ++i) {
        if (id[i] < '0' || id[i] > '9') return -1;
        index = index * 10 + (id[i] - '0');
    }
    return index;
}

std::vector<Element>& ChapterMenu::rowSlots() {
    // The tree is built once, so its path is fixed: root > panel > list.
    return root_.children[0].children[1].children;
}

void ChapterMenu::placeWindow(int focusRow) {
    const int count = static_cast<int>(entries_.size());
    const int rows = std::min(count, kVisibleRows);
    if (focusRow >= 0 && focusRow < count) {
        if (focusRow < windowStart_) windowStart_ = focusRow;
        if (focusRow >= windowStart_ + rows) windowStart_ = focusRow - rows + 1;
    }
    windowStart_ = std::clamp(windowStart_, 0, std::max(0, count - rows));
}

void ChapterMenu::rewriteRow(Element& row, int index) {
    row.text.clear();
    if (index == currentIndex_) row.text.append(kCurrentMarker);
    if (index >= 0 && index < static_cast<int>(entries_.size())) row.text += entries_[index].label;
}

void ChapterMenu::rewriteRows() {
    if (entries_.empty()) return;
    std::vector<Element>& slots = rowSlots();
    graph_.landingOrder.resize(slots.size());
    const int rows = static_cast<int>(slots.size());
    for (int slot = 0; slot < rows; ++slot) {
        const int index = windowStart_ + slot;
        assignRowId(slots[slot].id, index);
        rewriteRow(slots[slot], index);
        graph_.landingOrder[slot].assign(slots[slot].id);
    }
}

void ChapterMenu::build() {
    const int count = static_cast<int>(entries_.size());
    const int rows = std::min(count, kVisibleRows);

    root_ = Element{};
    root_.id = "chapter-menu-root";
    root_.style.flow = Flow::Column;
    constexpr int width = 548;
    constexpr int height = kListHeight + 48 + 34 + 14;
    root_.style.padding = Insets{theme::kCanvasWidth - theme::kSafeMargin - width,
                                 theme::kCanvasHeight - 218 - height, theme::kSafeMargin, 218};

    Element panel;
    panel.id = "chapter-menu-panel";
    panel.style.flow = Flow::Column;
    panel.style.gap = 14;
    panel.style.padding = Insets{24, 24, 24, 24};
    panel.style.decoration = Decoration::Glass;
    panel.style.background = Rgb{30, 32, 40};
    panel.style.opacity = 224;
    panel.style.radius = 36;
    panel.children.push_back(label("chapter-menu-title", "Chapters", 24, TextRole::Heading, false, 1, 34));

    Element list;
    list.id = std::string(kListId);
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.height = AxisSize{kListHeight};
    list.style.clipChildren = true;

    graph_ = FocusGraph{};
    // One slot per visible row: the count never changes with the window, so a
    // scroll only rewrites the slots.
    const int end = std::min(count, windowStart_ + rows);
    for (int i = windowStart_; i < end; ++i) {
        Element row;
        row.type = ElementType::Button;
        row.id = rowId(i);
        rewriteRow(row, i);
        row.focusable = true;
        row.style.height = AxisSize{kRowHeight};
        row.style.radius = kRowHeight / 2;
        row.style.background = Rgb{28, 31, 42};
        row.style.opacity = 0;
        row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 22);
        list.children.push_back(std::move(row));
        graph_.landingOrder.push_back(rowId(i));
    }
    if (entries_.empty()) list.children.push_back(label("chapter-menu-empty", "No chapters", 28, TextRole::Body));
    panel.children.push_back(std::move(list));
    root_.children.push_back(std::move(panel));
    solveLayout(root_, LayoutConstraints{1920, 1080});
    ++treeBuilds_;
}

void ChapterMenu::setCurrentIndex(int index) {
    if (index == currentIndex_) return;
    const int previous = currentIndex_;
    currentIndex_ = index;
    if (entries_.empty()) return;
    // Only the mark moves: the tree, the window and focus stay where the
    // viewer left them.
    std::vector<Element>& slots = rowSlots();
    for (const int changed : {previous, index}) {
        if (changed < windowStart_ || changed >= windowStart_ + static_cast<int>(slots.size()))
            continue;
        rewriteRow(slots[changed - windowStart_], changed);
    }
}

ChapterMenu::Action ChapterMenu::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            if (entries_.empty()) return Action::None;
            const int next = focusedIndex() + (key == RemoteKey::Up ? -1 : 1);
            if (next < 0 || next >= static_cast<int>(entries_.size())) return Action::None;
            const int previousStart = windowStart_;
            placeWindow(next);
            if (windowStart_ != previousStart) rewriteRows();
            // Focus lands on the row the viewer asked for inside the window
            // that has just followed it.
            focus_.restore(root_, graph_, rowId(next));
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        case RemoteKey::Enter:
            return focusedIndex() >= 0 ? Action::Selected : Action::None;
        case RemoteKey::Back:
            return Action::Dismissed;
        default:
            return Action::None;
    }
}

} // namespace ui
