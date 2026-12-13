#pragma once

#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/paint.hpp"
#include "ui/shell.hpp"

namespace ui {

// Ordered paint list for the shell: full-canvas clear first, then every
// visible focusable element. The focused element uses its eased pose
// (scale about the center, lifted upward); logical rects are untouched.
std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear);

// Route-agnostic form used by screens that are not ui::Shell (e.g. Sources):
// same paint list, with the focus pose supplied by the screen's animator.
using PoseSource = std::function<FocusPose(std::string_view)>;
std::vector<PaintRect> buildScreenPaint(const Element& root, std::string_view focusedId,
                                        const PoseSource& pose, Rgb clear);

} // namespace ui
