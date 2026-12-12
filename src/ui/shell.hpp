#pragma once

#include <string>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// The single interactive route for M2: a minimal shell hosting the widget
// tree, focused by an explicit graph and animated by the frame clock.
class Shell {
public:
    explicit Shell(FrameTime now);
    bool handleKey(RemoteKey key, FrameTime now);
    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

private:
    std::string focusedLabel() const;
    void setStatus(const std::string& text);

    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
