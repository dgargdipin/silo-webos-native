#pragma once

#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// The terminal recovery sheet shown when an involuntary refill times out (or a
// future typed terminal condition needs the same choices). It owns the
// interactive Retry / Versions / Back controls and traps focus while visible;
// the caller carries the returned choice through the ordinary application and
// session paths. Back is the same action as the Back button.
class RecoverySheet {
public:
    enum class Choice { None, Retry, Versions, Back };

    static constexpr std::string_view kRootId = "recovery-root";
    static constexpr std::string_view kTitleId = "recovery-title";
    static constexpr std::string_view kReasonId = "recovery-reason";
    static constexpr std::string_view kReasonCodeId = "recovery-reason-code";
    static constexpr std::string_view kRetryId = "recovery-retry";
    static constexpr std::string_view kVersionsId = "recovery-versions";
    static constexpr std::string_view kBackId = "recovery-back";

    // Which actions the sheet actually offers. Refill timeout offers all three;
    // a refused Dolby Vision P7 start offers only Versions (when alternatives
    // exist) and Back, never a fake Retry.
    struct Actions {
        bool retry = true;
        bool versions = true;
        bool back = true;
    };
    RecoverySheet(std::string title, std::string reason, std::string reasonCode,
                  FrameTime now);
    RecoverySheet(std::string title, std::string reason, std::string reasonCode,
                  FrameTime now, Actions actions);

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    Choice handleKey(RemoteKey key, FrameTime now);
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

private:
    void build();

    std::string title_;
    std::string reason_;
    std::string reasonCode_;
    Actions actions_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
