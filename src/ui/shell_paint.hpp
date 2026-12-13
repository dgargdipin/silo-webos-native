#pragma once

#include <span>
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

} // namespace ui
