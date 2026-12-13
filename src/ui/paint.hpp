#pragma once

#include <vector>

#include "ui/element.hpp"

namespace ui {

// One opaque fill in logical canvas coordinates, already clipped to the
// element's effective clip rect.
struct PaintCommand {
    Rect rect;
    Rgb color;
    bool operator==(const PaintCommand&) const = default;
};

// Preorder paint list for the visible tree: only elements with a background
// color emit a command, and each command is intersected with the element's
// clip so a renderer never needs to know about clipping.
std::vector<PaintCommand> buildPaintCommands(const Element& root);

// Shell-facing name for the same record (see shell_paint.hpp).
using PaintRect = PaintCommand;

} // namespace ui
