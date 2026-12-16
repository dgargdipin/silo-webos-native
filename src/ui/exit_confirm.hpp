#pragma once

#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// Native Home Exit confirmation. Focus starts on Cancel so an accidental Back
// or OK never exits; Cancel restores the caller's previous route/focus intact
// because the screen underneath is never rebuilt or replaced. Confirm reports
// the one exit decision to the platform close coordinator.
class ExitConfirm {
public:
    enum class Choice { None, Cancel, Confirm };

    static constexpr std::string_view kRootId = "exit-confirm-root";
    static constexpr std::string_view kPanelId = "exit-confirm-panel";
    static constexpr std::string_view kTitleId = "exit-confirm-title";
    static constexpr std::string_view kBodyId = "exit-confirm-body";
    static constexpr std::string_view kCancelId = "exit-confirm-cancel";
    static constexpr std::string_view kConfirmId = "exit-confirm-exit";

    explicit ExitConfirm(FrameTime now);

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    Choice handleKey(RemoteKey key, FrameTime now);
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

private:
    void build();

    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
