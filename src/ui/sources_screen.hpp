#pragma once

#include <string>

#include "media/sources_model.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// First production-shaped M3 screen: the registered sources as a focusable
// list. It owns no playback; the caller acts on OpenSelected and on the
// recovery actions.
class SourcesScreen {
public:
    enum class Action { None, OpenSelected, AddSource, Back, Retry, Remove };
    // Always-present first row: opens the URL/path entry screen.
    static constexpr std::string_view kAddRowId = "source-add";
    // Recovery actions for the focused unavailable row: a retry and a remove,
    // so a viewer with only the remote can still recover the source.
    static constexpr std::string_view kRetryId = "recovery-retry";
    static constexpr std::string_view kRemoveId = "recovery-remove";

    // Rows laid out at once; the window follows focus through longer lists and
    // shrinks by one while the recovery actions occupy the last slot.
    static constexpr int kVisibleRows = 8;

    explicit SourcesScreen(media::SourcesModel& model, FrameTime now,
                           bool reserveTopBar = false);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // Index into SourcesModel::sources() of the focused row, -1 when no row
    // (or a recovery action) holds focus. This is the row OpenSelected opens;
    // the model selection is kept equal to it on every move.
    int focusedIndex() const;
    // Row whose recovery actions are open, -1 when the actions are closed.
    // Computed from the stable source id, never remembered as an index: an
    // earlier row disappearing cannot retarget the confirmation.
    int recoveryIndex() const;
    // Stable id of the source the recovery actions were armed on, empty when
    // closed.
    const std::string& recoverySourceId() const { return recoverySourceId_; }
    // Closes the recovery actions and returns focus to that source's row.
    void closeRecovery(FrameTime now);
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }
    // Rebuild rows after the model changes (keeps focus when possible).
    void refresh(FrameTime now);

    Action handleKey(RemoteKey key, FrameTime now);
    // Status line under the list (open failures, "Opening ...", session-only).
    void setStatus(const std::string& text);
    const std::string& status() const { return status_; }

    // Moves focus to a row of the current model (-1 keeps the add row). Used
    // when the list changes under the viewer: a source they just added is the
    // one they want to open, and a removed row must not leave focus dangling.
    void focusRow(int index, FrameTime now);

private:
    // Rebuilds the row window around focusRow (-1: nothing openable). Focus
    // lands on the recovery actions while they are open.
    void build(int focusRow);
    Action handleRecoveryKey(RemoteKey key, FrameTime now);

    std::string status_;
    media::SourcesModel& model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    int windowStart_ = 0;
    std::string recoverySourceId_;
    std::string focusedSourceId_;
    bool reserveTopBar_ = false;
};

} // namespace ui
