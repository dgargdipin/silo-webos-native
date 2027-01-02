#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ui {

struct Image {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;
    // Optional 4-byte-aligned RGBA pixel buffer for zero-swizzle Mali GLES2
    // uploads; when populated, GPU renderers prefer rgba over rgb.
    std::vector<std::uint8_t> rgba;
    // Optional precomputed 48x27 low-pass frost map built on the decode worker
    // thread so hero transitions never run a CPU blur loop on the frame thread.
    std::shared_ptr<const Image> frost;
};

// Integer logical geometry on the 1920x1080 UI canvas.
struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Rgb&) const = default;
};

// Compact external/catalogue score pill ("IMDb 8.4", "RT 94%", "MAL 8.7", "TMDB 7.9").
struct RatingChip {
    std::string source; // "imdb", "rt_critic", "rt_audience", "mal", "anilist", "tmdb"
    std::string label;  // formatted pill text
    int score = 0;      // 0..100 normalized for fresh/rotten styling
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

// Font weight axis mapped to static Inter TTF faces (with graceful fallback
// to the primary face when a single-weight font is loaded in tests).
enum class FontWeight { Regular, Medium, SemiBold, Bold, ExtraBold };

// Resolution-independent SDF vector icons rendered directly in GlesShellPainter.
enum class IconKind {
    None,
    Play,
    Pause,
    Search,
    SkipBack,
    SkipForward,
    PrevChapter,
    NextChapter,
    Chapters,
    Audio,
    Subtitles,
    Settings,
    Check,
    Plus,
    Back,
    Restart,
    Versions,
    Home,
    Sources,
    Clear,
    Backspace,
    Space,
    ChevronRight,
    Film,
    Microphone,
};

enum class GradientDir { None, Vertical, Horizontal };

// Per-element text presentation. `basePx` 0 means the role's theme default;
// when set it is the unscaled pixel size (display text scale is applied in
// paint). `ellipsis`/`wrap`/`maxLines` are measured within the element's own
// clip, so one long label cannot run into its neighbours.
struct TextStyle {
    TextRole role = TextRole::Body;
    FontWeight weight = FontWeight::Regular;
    bool weightExplicit = false;
    int basePx = 0;
    bool wrap = false;
    bool ellipsis = true;
    int maxLines = 1;
    bool hidden = false;
    int letterSpacingPx = 0;
    std::optional<Rgb> color;
    bool operator==(const TextStyle&) const = default;
};

enum class Decoration { Plain, Hero, Cover, Navigation, Tab, Action, Panel, Glass, Scrim, Circle, Image, Logo };
enum class FocusStyle { SolidPill, LuminousGlass };
struct Style {
    Decoration decoration = Decoration::Plain;
    FocusStyle focusStyle = FocusStyle::SolidPill;
    std::string artwork; // private Ether image ticket, excluded from debug projections
    std::shared_ptr<const Image> inlineImage; // optional direct CPU RGB image (e.g. QR code)
    bool centered = false;
    bool alignRight = false;
    Flow flow = Flow::Column;
    AxisSize width, height;
    Insets padding;
    int gap = 0;
    bool visible = true;
    bool clipChildren = false;
    int radius = -1; // -1 = use decoration default
    uint8_t opacity = 255;
    std::optional<Rgb> background;
    std::optional<Rgb> background2;
    uint8_t opacity2 = 255;
    GradientDir gradient = GradientDir::None;
    std::optional<Rgb> borderColor;
    uint8_t borderAlpha = 0;
    int borderWidth = 0;
    IconKind icon = IconKind::None;
    std::optional<Rgb> iconColor;
    int iconSize = 0;
    bool badgeTopLeft = false;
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
    // Optional short presentation for the TV. Keep the full label for
    // diagnostics and identification of different versions or sources.
    std::string displayText{};
    const std::string& label() const { return displayText.empty() ? text : displayText; }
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
