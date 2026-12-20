#pragma once

#include <vector>
#include <memory>

#include "ui/element.hpp"

namespace ui {

struct Image {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;
};

// A solid, rounded, gradient, shadowed, icon or textured surface in logical canvas coordinates.
struct PaintCommand {
    Rect rect;
    Rgb color;
    int radius = 0;
    Decoration decoration = Decoration::Plain;
    std::shared_ptr<const Image> image{};
    int stroke = 0;
    int fullHeight = 0; // original cover height for a cropped shelf peek
    uint8_t alpha = 255;
    Rgb color2{};
    uint8_t alpha2 = 255;
    GradientDir gradient = GradientDir::None;
    Rgb borderColor{255, 255, 255};
    uint8_t borderAlpha = 0;
    float borderWidth = 0.0f;
    float shadowSize = 0.0f;
    uint8_t shadowAlpha = 0;
    float shadowOffsetY = 0.0f;
    IconKind icon = IconKind::None;
    Rgb iconColor{255, 255, 255};
    uint8_t iconAlpha = 255;
    bool operator==(const PaintCommand&) const = default;
};

// Preorder paint list for the visible tree: only elements with a background
// color emit a command, and each command is intersected with the element's
// clip so a renderer never needs to know about clipping.
std::vector<PaintCommand> buildPaintCommands(const Element& root);

// Shell-facing name for the same record (see shell_paint.hpp).
using PaintRect = PaintCommand;

} // namespace ui
