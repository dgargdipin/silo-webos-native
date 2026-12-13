#include "ui/chapter_menu.hpp"

#include <algorithm>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 64;
constexpr int kRowGap = theme::kSpaceXs;
// Rows scroll under a fixed-height window, so a long list never grows the
// overlay past the panel.
constexpr int kListHeight =
    ChapterMenu::kVisibleRows * kRowHeight + (ChapterMenu::kVisibleRows - 1) * kRowGap;
constexpr std::string_view kRowPrefix = "chapter-menu-row-";

std::string rowId(int index) { return std::string(kRowPrefix) + std::to_string(index); }

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

} // namespace

ChapterMenu::ChapterMenu(const player::ChapterNavigation& chapters, int currentIndex)
    : entries_(chapters.entries()), currentIndex_(currentIndex) {
    const int count = static_cast<int>(entries_.size());
    // Land on the chapter being watched; a position before the first chapter,
    // or no chapter at all, starts at the top.
    build(currentIndex_ >= 0 && currentIndex_ < count ? currentIndex_ : 0);
    animator_.reset(focus_.focusedId());
}

int ChapterMenu::focusedIndex() const {
    const std::string& id = focus_.focusedId();
    if (id.rfind(kRowPrefix, 0) != 0) return -1;
    try {
        return std::stoi(id.substr(kRowPrefix.size()));
    } catch (const std::exception&) {
        return -1;
    }
}

void ChapterMenu::build(int focusRow) {
    const int count = static_cast<int>(entries_.size());
    const int rows = std::min(count, kVisibleRows);
    if (focusRow >= 0 && focusRow < count) {
        if (focusRow < windowStart_) windowStart_ = focusRow;
        if (focusRow >= windowStart_ + rows) windowStart_ = focusRow - rows + 1;
    }
    windowStart_ = std::clamp(windowStart_, 0, std::max(0, count - rows));

    root_ = Element{};
    root_.id = "chapter-menu-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{560, 140, 560, 140};

    Element panel;
    panel.id = "chapter-menu-panel";
    panel.style.flow = Flow::Column;
    panel.style.gap = theme::kSpaceMd;
    panel.style.padding = Insets{theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl,
                                 theme::kSpaceXl};
    panel.style.background = theme::kSurface;
    panel.children.push_back(label("chapter-menu-title", "Chapters", 48));

    Element list;
    list.id = "chapter-menu-list";
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.height = AxisSize{kListHeight};
    list.style.clipChildren = true;

    graph_ = FocusGraph{};
    const int end = std::min(count, windowStart_ + rows);
    for (int i = windowStart_; i < end; ++i) {
        Element row;
        row.type = ElementType::Button;
        row.id = rowId(i);
        row.text = (i == currentIndex_ ? std::string(kCurrentMarker) : std::string()) +
                   entries_[i].label;
        row.focusable = true;
        row.style.height = AxisSize{kRowHeight};
        list.children.push_back(std::move(row));
        graph_.landingOrder.push_back(rowId(i));
    }
    if (entries_.empty()) list.children.push_back(label("chapter-menu-empty", "No chapters", 48));
    panel.children.push_back(std::move(list));
    root_.children.push_back(std::move(panel));
    solveLayout(root_, LayoutConstraints{1920, 1080});

    if (focusRow >= 0 && focusRow < count)
        focus_.restore(root_, graph_, rowId(focusRow));
    else
        focus_.reconcile(root_, graph_);
}

void ChapterMenu::setCurrentIndex(int index) {
    if (index == currentIndex_) return;
    currentIndex_ = index;
    build(focusedIndex());
}

ChapterMenu::Action ChapterMenu::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            if (entries_.empty()) return Action::None;
            const int next = focusedIndex() + (key == RemoteKey::Up ? -1 : 1);
            if (next < 0 || next >= static_cast<int>(entries_.size())) return Action::None;
            build(next);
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
