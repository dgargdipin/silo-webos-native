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

// Visual text roles. The role is a render input, not a layout side effect:
// paint resolves the role (and an optional unscaled base size) against the
// theme's current display scale, then asks the text engine for that exact size.
enum class TextRole { Title, Heading, Body, Caption, Control };

// Per-element text presentation. `basePx` 0 means the role's theme default;
// when set it is the unscaled pixel size (display text scale is applied in
// paint). `ellipsis`/`wrap`/`maxLines` are measured within the element's own
// clip, so one long label cannot run into its neighbours.
struct TextStyle {
    TextRole role = TextRole::Body;
    int basePx = 0;
    bool wrap = false;
    bool ellipsis = true;
    int maxLines = 1;
    bool hidden = false;
    std::optional<Rgb> color;
    bool operator==(const TextStyle&) const = default;
};

enum class Decoration { Plain, Hero, Cover, Navigation, Tab, Action, Panel };
struct Style {
    Decoration decoration = Decoration::Plain;
    std::string artwork; // private Ether image ticket, excluded from debug projections
    bool centered = false;
    Flow flow = Flow::Column;
    AxisSize width, height;
    Insets padding;
    int gap = 0;
    bool visible = true;
    bool clipChildren = false;
    std::optional<Rgb> background;
    TextStyle text;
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
