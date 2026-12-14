#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "player/chapter_navigation.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// Chapter list overlay drawn over playback. It owns no playback and performs
// no seek: Enter reports the chosen chapter by index and the caller seeks
// through the ordinary session path. The tree is solved against the full
// canvas, so it is painted over the video frame rather than replacing it.
//
// Retained, not rebuilt per key: the tree is built once and holds one fixed
// row slot per visible row, so a scroll rewrites the window's ids and texts in
// place and a marker update rewrites one row's text. Focus and the window only
// move when the viewer moves them.
class ChapterMenu {
public:
    enum class Action { None, Selected, Dismissed };
    // Rows laid out at once; a longer list scrolls with focus.
    static constexpr int kVisibleRows = 8;
    // Row prefix marking the chapter the observed position is in. The bitmap
    // font is ASCII only, so the mark is text and not a glyph.
    static constexpr std::string_view kCurrentMarker = "* ";

    // chapters: the navigation built for the current attempt. currentIndex:
    // the chapter the observed position is in (-1 when the position is before
    // the first chapter). Entries are copied; lifetime is the menu's own.
    ChapterMenu(const player::ChapterNavigation& chapters, int currentIndex);

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // Chapter index holding focus, -1 when the list is empty.
    int focusedIndex() const;
    // First laid-out row, so a caller can assert the scrolling window.
    int windowStart() const { return windowStart_; }
    int currentIndex() const { return currentIndex_; }
    // Trees built so far: one per menu. A scroll or a marker update rewrites
    // the existing rows and adds none.
    int treeBuilds() const { return treeBuilds_; }
    // Playback crossed a chapter boundary while the menu stayed open: the mark
    // follows the observed position, focus does not move.
    void setCurrentIndex(int index);
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    // Up/Down move focus and scroll the window; Enter selects the focused
    // chapter; Back closes. Left/Right are not this overlay's business.
    Action handleKey(RemoteKey key, FrameTime now);

private:
    void build();
    // Row slots of the built tree, in window order.
    std::vector<Element>& rowSlots();
    // Window start that keeps `focusRow` inside the visible rows, clamped to
    // the list.
    void placeWindow(int focusRow);
    // Rewrites every row slot for the current window.
    void rewriteRows();
    // Rewrites one row's text (its mark and name).
    void rewriteRow(Element& row, int index);

    std::vector<player::ChapterEntry> entries_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    int currentIndex_ = -1;
    int windowStart_ = 0;
    int treeBuilds_ = 0;
};

} // namespace ui
