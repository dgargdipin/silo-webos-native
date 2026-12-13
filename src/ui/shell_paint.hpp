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

} // namespace ui
