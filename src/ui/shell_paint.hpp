#pragma once

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/paint.hpp"
#include "ui/shell.hpp"
#include "ui/text_engine.hpp"
#include "ui/text_layout.hpp"
#include "ui/theme.hpp"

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

// Where the paint list gets its glyphs. A null `engine` keeps the M2 5x7
// bitmap font, so the committed M2 goldens stay byte-identical; passing an
// already sized engine rasterizes the loaded face instead and never falls
// back to the bitmap one.
struct TextPaintOptions {
    const TextEngine* engine = nullptr;
};

// One rasterized text run for a painter that can composite coverage (GLES:
// upload `coverage` as an ALPHA texture, draw it at `dest`, scissor to
// `clip`). The software reference draws the same coverage as rects instead.
struct TextLayer {
    Rect dest;
    Rect clip;
    Rgb color;
    CoverageSurface coverage;
};

// Paint list plus the glyph coverage an opaque-rect rasterizer cannot express.
// A failed or unloaded engine is reported here rather than painting a
// silently textless frame.
struct ShellPaintList {
    std::vector<PaintRect> paint;
    std::vector<TextLayer> textLayers;
    bool textOk = true;
    std::string textError;
    int missingGlyphs = 0;
};

// Engine-text variant of buildShellPaint: element rects are identical, text
// runs are emitted as one rect per covered pixel run (`paint`, for the
// software rasterizer) and as coverage layers (`textLayers`, for GLES).
ShellPaintList buildShellPaintList(const Shell& shell, FrameTime now, Rgb clear,
                                   const TextPaintOptions& options);
ShellPaintList buildScreenPaintList(const Element& root, std::string_view focusedId,
                                    const PoseSource& pose, Rgb clear,
                                    const TextPaintOptions& options);

// One glyph a textured painter draws straight from ui::TextEngine::atlas():
// the atlas cell it samples (at 1:1, nearest filtering), the destination pixel
// rect and the clip it obeys. A text run is N quads, never N per-pixel
// rectangles.
struct GlyphQuad {
    Rect dest;
    Rect clip;
    Rect source; // cell rect inside the atlas sheet
    Rgb color;
    uint8_t alpha = 255;
    float offsetX = 0.0f;
    float offsetY = 0.0f;
    bool operator==(const GlyphQuad&) const = default;
};

// What one frame paints: opaque rectangles for fills and textured quads for
// text. Both spans point into the FramePainter that produced them and stay
// valid until its next beginFrame().
struct UiFrame {
    std::span<const PaintRect> rectangles;
    std::span<const GlyphQuad> glyphs;
};

// Everything one append() walk needs: which element owns the lifted focus
// pose, the pose source that animates it, the glyph source, and the clip and
// text colour the whole subtree inherits.
struct PaintContext {
    std::function<std::shared_ptr<const Image>(std::string_view, bool)> artwork;
    std::string_view focusedId;
    const PoseSource* pose = nullptr;   // null: neutral pose everywhere
    const TextEngine* engine = nullptr; // null: M2 bitmap font, painted as rects
    Rect clip{0, 0, theme::kCanvasWidth, theme::kCanvasHeight};
    Rgb text = theme::kTextPrimary;
    Rgb background = theme::kSurface;
};

// Retained frame buffers: beginFrame() rewinds, append() fills, finish() lends
// the result to the renderer. Capacity survives the frame, so a warm frame
// allocates nothing and the caller never owns a buffer.
class FramePainter {
public:
    void beginFrame();
    // Paints `element` and its descendants: every visible fill as a rectangle,
    // every text run as glyph quads from the engine's atlas (or as bitmap rects
    // when the context carries no engine). No full-canvas clear is emitted, so
    // an exported video plane stays visible around what a screen paints.
    void append(const Element& element, const PaintContext& context);
    UiFrame finish();

    // A failed or unloaded engine is reported here rather than painting a
    // silently textless frame.
    bool textOk() const { return textOk_; }
    const std::string& textError() const { return textError_; }

private:
    void appendNode(const Element& element, const PaintContext& context, Rect inheritedClip,
                    Rgb inheritedBackground, Rgb inheritedText,
                    float inheritedOffsetX = 0.0f, float inheritedOffsetY = 0.0f);

    std::vector<PaintRect> rectangles_;
    std::vector<GlyphQuad> glyphs_;
    const TextEngine* pinnedEngine_ = nullptr;
    bool textOk_ = true;
    std::string textError_;
};

} // namespace ui
