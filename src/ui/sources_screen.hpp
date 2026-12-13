#pragma once

#include <string>

#include "media/sources_model.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// First production-shaped M3 screen: the registered sources as a focusable
// list. It owns no playback; the caller acts on OpenSelected.
class SourcesScreen {
public:
    enum class Action { None, OpenSelected, AddSource, Back };
    // Always-present first row: opens the URL/path entry screen.
    static constexpr std::string_view kAddRowId = "source-add";

    // Rows laid out at once; the window follows focus through longer lists.
    static constexpr int kVisibleRows = 8;

    explicit SourcesScreen(media::SourcesModel& model, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // Index into SourcesModel::sources() of the focused row, -1 when no row
    // is openable. This is the row OpenSelected opens; the model selection
    // is kept equal to it on every move.
    int focusedIndex() const;
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }
    // Rebuild rows after the model changes (keeps focus when possible).
    void refresh(FrameTime now);

    Action handleKey(RemoteKey key, FrameTime now);
    // Status line under the list (open failures, "Opening ...", empty note).
    void setStatus(const std::string& text);

private:
    // Rebuilds the row window around focusIndex (-1: nothing openable).
    void build(int focusIndex);
    std::string status_;

    media::SourcesModel& model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    int windowStart_ = 0;
};

} // namespace ui
