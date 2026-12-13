#include "ui/shell_paint.hpp"

#include <algorithm>
#include <cmath>

#include "ui/bitmap_font.hpp"
#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr Rgb kFocusedButton{0x31, 0x54, 0x71};
constexpr Rgb kButton{0x24, 0x40, 0x5A};
constexpr Rgb kShadow{0x0A, 0x14, 0x1E};
constexpr Rgb kText{0xE6, 0xEE, 0xF5};
constexpr int kTextScale = 3;
constexpr int kAdvance = (kBitmapGlyphW + 1) * kTextScale;
constexpr int kLineHeight = (kBitmapGlyphH + 2) * kTextScale;

// Bitmap text as ordinary rectangles: horizontal runs per glyph row, so both
// backends consume exactly the same paint list.
void appendText(std::vector<PaintRect>& paint, const Element& e) {
    if (e.text.empty()) return;
    const Rect bounds = intersect(e.rect, e.clip);
    int penX = e.rect.x + 4;
    int penY = e.rect.y + 4;
    for (char ch : e.text) {
        if (ch == '\n') {
            penX = e.rect.x + 4;
            penY += kLineHeight;
            continue;
        }
        const uint8_t* rows = bitmapGlyph(ch);
        if (rows) {
            for (int row = 0; row < kBitmapGlyphH; ++row) {
                int col = 0;
                while (col < kBitmapGlyphW) {
                    const auto bit = [&](int c) { return rows[row] & (1u << (kBitmapGlyphW - 1 - c)); };
                    if (!bit(col)) { ++col; continue; }
                    int run = 0;
                    while (col + run < kBitmapGlyphW && bit(col + run)) ++run;
                    const Rect r = intersect(
                        Rect{penX + col * kTextScale, penY + row * kTextScale, run * kTextScale, kTextScale},
                        bounds);
                    if (r.w > 0 && r.h > 0) paint.push_back(PaintRect{r, kText});
                    col += run;
                }
            }
        }
        penX += kAdvance;
    }
}

} // namespace

std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear) {
    return buildScreenPaint(shell.root(), shell.focusedId(),
                            [&shell, now](std::string_view id) { return shell.pose(id, now); }, clear);
}

std::vector<PaintRect> buildScreenPaint(const Element& root, std::string_view focusedId,
                                        const PoseSource& poseFor, Rgb clear) {
    std::vector<PaintRect> paint;
    paint.push_back(PaintRect{Rect{0, 0, 1920, 1080}, clear});
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!e.visible) return;
        if (!e.focusable) {
            appendText(paint, e);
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
        appendText(paint, e);
    });
    return paint;
}

} // namespace ui
