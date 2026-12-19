#pragma once

#include <vector>
#include <memory>

#include "ui/element.hpp"

namespace ui {

struct Image {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;
};

// A solid, rounded or textured surface in logical canvas coordinates.
struct PaintCommand {
    Rect rect;
    Rgb color;
    int radius = 0;
    Decoration decoration = Decoration::Plain;
    std::shared_ptr<const Image> image{};
    int stroke = 0;
    int fullHeight = 0; // original cover height for a cropped shelf peek
    bool operator==(const PaintCommand&) const = default;
};

// Preorder paint list for the visible tree: only elements with a background
// color emit a command, and each command is intersected with the element's
// clip so a renderer never needs to know about clipping.
std::vector<PaintCommand> buildPaintCommands(const Element& root);

// Shell-facing name for the same record (see shell_paint.hpp).
using PaintRect = PaintCommand;

} // namespace ui
