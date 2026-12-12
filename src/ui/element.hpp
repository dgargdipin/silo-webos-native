#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ui {

// Integer logical geometry on the 1920x1080 UI canvas.
struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Rgb&) const = default;
};

struct Insets {
    int left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const Insets&) const = default;
};

// One axis of a style size: fixed pixels when set, otherwise the solver
// distributes the parent's remaining extent subject to min.
struct AxisSize {
    std::optional<int> px;
    int min = 0;
    bool operator==(const AxisSize&) const = default;
};

enum class Flow { Row, Column };
enum class ElementType { Container, Label, Button };

struct Style {
    Flow flow = Flow::Column;
    AxisSize width, height;
    Insets padding;
    int gap = 0;
    bool visible = true;
    bool clipChildren = false;
    std::optional<Rgb> background;
};

// Retained element. IDs are stable across frames and unique per route;
// rect/clip/visible are solver outputs (see layout), never inputs.
struct Element {
    ElementType type = ElementType::Container;
    std::string id, text;
    Style style;
    bool focusable = false;
    bool enabled = true;
    std::vector<Element> children;
    Rect rect, clip;
    bool visible = false;
};

std::string_view elementTypeName(ElementType type);

// True when every node has a nonempty ID and no ID repeats.
bool validateElementIds(const Element& root);

Element* findElement(Element& root, std::string_view id);
const Element* findElement(const Element& root, std::string_view id);

// Preorder visit; parent is null for the root. Returned lookup pointers
// are temporary borrows into the tree.
void visitPreorder(const Element& root,
                   const std::function<void(const Element&, const Element*)>& visit);

} // namespace ui
