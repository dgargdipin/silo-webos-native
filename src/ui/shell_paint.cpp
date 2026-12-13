#include "ui/shell_paint.hpp"

#include <algorithm>
#include <cmath>

#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr Rgb kFocusedButton{0x31, 0x54, 0x71};
constexpr Rgb kButton{0x24, 0x40, 0x5A};
constexpr Rgb kShadow{0x0A, 0x14, 0x1E};
constexpr Rgb kText{0xE6, 0xEE, 0xF5};

// The software reference rasterizer paints opaque rects only: a pixel at or
// above half coverage paints, the rest stays clear.
constexpr std::uint8_t kOpaqueCoverage = 128;

// Text state for one walk: the bitmap font when `engine` is null, the real
// face otherwise, plus the failures that must not become a blank frame.
struct TextPainter {
    const TextEngine* engine = nullptr;
    std::vector<TextLayer> layers;
    bool ok = true;
    std::string error;
    int missingGlyphs = 0;
};

void appendEngineText(TextPainter& text, std::vector<PaintRect>& paint, std::string_view content,
                      int x, int y, Rect clip, Rgb color) {
    const RenderedText rendered = text.engine->renderUtf8(content, 0, RenderFlags{});
    if (!rendered.ok) {
        text.ok = false;
        if (text.error.empty()) text.error = rendered.error;
        return;
    }
    text.missingGlyphs += rendered.missingGlyphs;
    const CoverageSurface& coverage = rendered.coverage;
    if (coverage.width <= 0 || coverage.height <= 0) return;
    text.layers.push_back(
        TextLayer{Rect{x, y, coverage.width, coverage.height}, clip, color, coverage});
    for (int row = 0; row < coverage.height; ++row) {
        int col = 0;
        while (col < coverage.width) {
            if (coverage.at(col, row) < kOpaqueCoverage) {
                ++col;
                continue;
            }
            int run = 0;
            while (col + run < coverage.width && coverage.at(col + run, row) >= kOpaqueCoverage)
                ++run;
            const Rect r = intersect(Rect{x + col, y + row, run, 1}, clip);
            if (r.w > 0 && r.h > 0) paint.push_back(PaintRect{r, color});
            col += run;
        }
    }
}

// Element text at its usual inset: horizontal runs per glyph row for the
// bitmap font, face coverage for the engine, so both backends consume one
// paint list.
void appendText(std::vector<PaintRect>& paint, TextPainter& text, const Element& e) {
    if (e.text.empty()) return;
    const Rect clip = intersect(e.rect, e.clip);
    const int x = e.rect.x + 4;
    const int y = e.rect.y + 4;
    if (text.engine == nullptr) {
        appendTextRects(paint, e.text, x, y, clip, kText);
        return;
    }
    appendEngineText(text, paint, e.text, x, y, clip, kText);
}

void appendScreenPaint(std::vector<PaintRect>& paint, TextPainter& text, const Element& root,
                       std::string_view focusedId, const PoseSource& poseFor) {
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!e.visible) return;
        if (!e.focusable) {
            appendText(paint, text, e);
            return;
        }
        const bool focused = e.id == focusedId;
        // Every focusable element animates: the outgoing target eases back
        // to neutral while the incoming one lifts (never only the focused one).
        const FocusPose pose = poseFor(e.id);
        Rect r = e.rect;
        const int cx = r.x + r.w / 2;
        const int cy = r.y + r.h / 2;
        r.w = (int)std::lround(r.w * pose.scale);
        r.h = (int)std::lround(r.h * pose.scale);
        r.x = cx - r.w / 2;
        r.y = cy - r.h / 2 - (int)std::lround(pose.liftPx);
        const int shadow = (int)std::lround(pose.shadowOffsetPx);
        Rect shadowRect = intersect(Rect{r.x, r.y + shadow, r.w, r.h}, e.clip);
        r = intersect(r, e.clip);
        if (r.w <= 0 || r.h <= 0) return;
        if (shadow > 0 && shadowRect.w > 0 && shadowRect.h > 0)
            paint.push_back(PaintRect{shadowRect, kShadow});
        paint.push_back(PaintRect{r, focused ? kFocusedButton : kButton});
        appendText(paint, text, e);
    });
}

} // namespace

void appendTextRects(std::vector<PaintRect>& paint, std::string_view text, int x, int y, Rect clip,
                     Rgb color, int scale) {
    for (const Rect& r : textRunRects(text, x, y, scale, clip)) paint.push_back(PaintRect{r, color});
}

std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear) {
    return buildScreenPaint(shell.root(), shell.focusedId(),
                            [&shell, now](std::string_view id) { return shell.pose(id, now); }, clear);
}

std::vector<PaintRect> buildScreenPaint(const Element& root, std::string_view focusedId,
                                        const PoseSource& poseFor, Rgb clear) {
    return buildScreenPaintList(root, focusedId, poseFor, clear, {}).paint;
}

std::vector<PaintRect> buildOverlayPaint(const Element& root, std::string_view focusedId,
                                         const PoseSource& poseFor) {
    std::vector<PaintRect> paint;
    TextPainter text;
    appendScreenPaint(paint, text, root, focusedId, poseFor);
    return paint;
}

ShellPaintList buildShellPaintList(const Shell& shell, FrameTime now, Rgb clear,
                                   const TextPaintOptions& options) {
    return buildScreenPaintList(shell.root(), shell.focusedId(),
                                [&shell, now](std::string_view id) { return shell.pose(id, now); },
                                clear, options);
}

ShellPaintList buildScreenPaintList(const Element& root, std::string_view focusedId,
                                    const PoseSource& poseFor, Rgb clear,
                                    const TextPaintOptions& options) {
    ShellPaintList list;
    list.paint.push_back(PaintRect{Rect{0, 0, 1920, 1080}, clear});
    TextPainter text;
    text.engine = options.engine;
    if (text.engine != nullptr && !text.engine->ready()) {
        // An engine that never loaded its face is a failure to report, not a
        // reason to quietly draw the bitmap font underneath.
        list.textOk = false;
        list.textError = text.engine->error();
    }
    appendScreenPaint(list.paint, text, root, focusedId, poseFor);
    list.textLayers = std::move(text.layers);
    list.textOk = list.textOk && text.ok;
    if (list.textError.empty()) list.textError = text.error;
    list.missingGlyphs = text.missingGlyphs;
    return list;
}

} // namespace ui
