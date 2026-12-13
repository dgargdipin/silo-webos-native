#pragma once

#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/paint.hpp"
#include "ui/shell.hpp"
#include "ui/text_layout.hpp"

namespace ui {

// One text run as ordinary rectangles at an explicit origin and colour,
// clipped to `clip` (UTF-8 decoded, never split mid-sequence).
void appendTextRects(std::vector<PaintRect>& paint, std::string_view text, int x, int y, Rect clip,
                     Rgb color, int scale = kDefaultTextScale);

// Ordered paint list for the shell: full-canvas clear first, then every
// visible focusable element. The focused element uses its eased pose
// (scale about the center, lifted upward); logical rects are untouched.
std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear);

// Route-agnostic form used by screens that are not ui::Shell (e.g. Sources):
// same paint list, with the focus pose supplied by the screen's animator.
using PoseSource = std::function<FocusPose(std::string_view)>;
std::vector<PaintRect> buildScreenPaint(const Element& root, std::string_view focusedId,
                                        const PoseSource& pose, Rgb clear);

// Playback overlay form: identical element rects with no full-canvas clear,
// so an exported video plane stays visible underneath. Overlay elements carry
// their own bounds; nothing here paints the whole canvas.
std::vector<PaintRect> buildOverlayPaint(const Element& root, std::string_view focusedId,
                                         const PoseSource& pose);

} // namespace ui
