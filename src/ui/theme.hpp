#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "ui/element.hpp"

namespace ui::theme {

// Design tokens for the 1920x1080 canvas. Screens read these instead of
// hard-coding geometry, so a change of margin or text size lands in one place.
//
// Values are the measured M2/M3 production sizes: the safe margin sits inside
// the 5% title-safe area of a 1080p panel (96 px), the spacing scale is the
// 4 px grid the panels are laid out on, and the text sizes are the ems the
// FreeType engine is set to (ui::theme::kTextClock for a timeline clock).

inline constexpr int kCanvasWidth = 1920;
inline constexpr int kCanvasHeight = 1080;
// Safe margin every screen keeps from the canvas edge.
inline constexpr int kSafeMargin = 88;

// Spacing scale, pixels.
inline constexpr int kSpaceXs = 8;
inline constexpr int kSpaceSm = 12;
inline constexpr int kSpaceMd = 16;
inline constexpr int kSpaceLg = 24;
inline constexpr int kSpaceXl = 32;

// Text em sizes, pixels: caption, body, clock and title.
inline constexpr int kTextCaption = 20;
inline constexpr int kTextBody = 28;
inline constexpr int kTextClock = 32;
inline constexpr int kTextTitle = 40;

// Role defaults for paint when an element does not name an explicit base size.
inline constexpr int roleDefaultSize(TextRole role) {
    switch (role) {
        case TextRole::Title: return 84;
        case TextRole::Heading: return 48;
        case TextRole::Body: return kTextBody;
        case TextRole::Caption: return kTextCaption;
        case TextRole::Control: return 26;
    }
    return kTextBody;
}

inline constexpr FontWeight roleDefaultWeight(TextRole role) {
    switch (role) {
        case TextRole::Title: return FontWeight::ExtraBold;
        case TextRole::Heading: return FontWeight::Bold;
        case TextRole::Body: return FontWeight::Regular;
        case TextRole::Caption: return FontWeight::Medium;
        case TextRole::Control: return FontWeight::SemiBold;
    }
    return FontWeight::Regular;
}

inline TextStyle roleStyle(TextRole role, int basePx = 0, bool wrap = false, int maxLines = 1) {
    TextStyle style;
    style.role = role;
    style.weight = roleDefaultWeight(role);
    style.weightExplicit = false;
    style.basePx = basePx;
    style.wrap = wrap;
    style.maxLines = maxLines;
    style.ellipsis = true;
    return style;
}

inline TextStyle weightedStyle(TextRole role, FontWeight weight, int basePx = 0, bool wrap = false,
                               int maxLines = 1) {
    TextStyle style = roleStyle(role, basePx, wrap, maxLines);
    style.weight = weight;
    style.weightExplicit = true;
    return style;
}

// Home row geometry (Apple parity spec P0-3): dense poster and thumb cards,
// 40 px rail gap, two caption sizes and the in-art progress bar.
inline constexpr int kHomePosterWidth = 176;
inline constexpr int kHomePosterHeight = 264;
inline constexpr int kHomeThumbWidth = 360;
inline constexpr int kHomeThumbHeight = 200;
inline constexpr int kHomeCardGap = 40;
inline constexpr int kHomeCaptionTitleSize = 24;
inline constexpr int kHomeCaptionSubtitleSize = 20;
inline constexpr int kHomeCaptionGap = 16;
inline constexpr int kHomeCaptionLineGap = 4;
inline constexpr int kHomeHeaderHeight = 36;
inline constexpr int kHomeHeaderGap = 20;
inline constexpr int kHomeProgressHeight = 4;
// Row band starts at 50% of the canvas height (spec P0-3).
inline constexpr float kRowBandStartFraction = 0.50f;
inline constexpr int kRowBandStartY = static_cast<int>(kCanvasHeight * kRowBandStartFraction);
// Landing content vertical offset: rows begin at 596 on a 1080 canvas.
inline constexpr int kLandingContentOffset = 56;
inline constexpr int kHomeRowBandTopY = kRowBandStartY + kLandingContentOffset;
inline constexpr int kHomeTopBarSlotHeight = 120; // barTopInset 56 + barHeight 64
// Card focus scale token (ruling 11: focus is scale + lift, not colour alone).
inline constexpr float kFocusScale = 1.05f;

// Skyline top bar tokens (Apple parity spec §1.2 / P0-1).
inline constexpr int kTopBarInsetTop = 56;
inline constexpr int kTopBarHeight = 64;
inline constexpr int kTopBarTabGap = 8;
inline constexpr int kTopBarTabLabelSize = 26;
inline constexpr int kTopBarTabPadH = 29;
inline constexpr int kTopBarTabPadV = 12;
inline constexpr int kTopBarIconSize = 58;
inline constexpr int kTopBarWordmarkWidth = 96;

// Focus marquee tokens (Apple parity spec §4.1-4.2 / P0-2).
inline constexpr int kMarqueeContentWidth = 880;
inline constexpr int kMarqueeSynopsisMaxWidth = 780;
inline constexpr int kMarqueeEyebrowSize = 17;
inline constexpr int kMarqueeTitleSize = 84;
inline constexpr int kMarqueeMetaSize = 20;
inline constexpr int kMarqueeSynopsisSize = 22;
inline constexpr int kMarqueeTickWidth = 26;
inline constexpr int kMarqueeTickHeight = 3;
inline constexpr int kMarqueeBottomInset = 540;

// Colours. Every surface is opaque; the video plane shows through what a
// screen never paints. Tuned to a quiet Apple TV / Silo tvOS screening room.
inline constexpr Rgb kSurface{11, 12, 16};
inline constexpr Rgb kSurfaceRaised{28, 30, 38};
inline constexpr Rgb kSurfaceGlass{34, 36, 46};
inline constexpr Rgb kButton{38, 42, 54};
// Legacy M2 software-painter focus colour (keeps M2 goldens byte-identical).
// FramePainter (GLES2 Apple TV UI) uses topBarFocused() warm-white + dark ink.
inline constexpr Rgb kButtonFocused{0x31, 0x54, 0x71};
inline constexpr Rgb kShadow{0x04, 0x05, 0x08};
inline constexpr Rgb kTextPrimary{0xF5, 0xF5, 0xF7};
inline constexpr Rgb kTextSecondary{0xC8, 0xCC, 0xD6};
inline constexpr Rgb kTextMuted{0x8E, 0x94, 0xA4};
inline constexpr Rgb kAccent{0x6E, 0xB6, 0xFF};
inline constexpr Rgb kTrack{56, 58, 68};
inline constexpr Rgb kProgress{0xF5, 0xF5, 0xF7};
// A list row the file cannot play: it carries its reason as text, and the fill
// tells it apart from the rows that can be chosen.
inline constexpr Rgb kRefusedRow{0x38, 0x1B, 0x22};
inline constexpr Rgb kDanger{0xE8, 0x5D, 0x64};
inline constexpr Rgb kSuccess{0x4C, 0xD9, 0x80};

// Top bar surfaces and states (Apple TV Skyline floating glass bar):
inline constexpr Rgb kTopBarRest{22, 24, 31};
inline constexpr Rgb kTopBarSelected{62, 65, 78};
inline constexpr Rgb kTopBarFocused{245, 245, 247};
inline constexpr Rgb kTopBarNormal{22, 24, 31};
inline constexpr Rgb kTopBarDimmed{11, 12, 16};
inline constexpr Rgb kStatusUnconfigured{130, 134, 146};
inline constexpr Rgb kStatusLoaded{92, 214, 141};
inline constexpr Rgb kStatusOffline{232, 93, 100};
inline constexpr Rgb kStatusLoading{170, 178, 194};

// Display presets (P0-10, ruling 11): Normal/Large text and Normal/High
// contrast. The preset is a simple local setting; no accessibility
// certification is claimed.
enum class TextSizePreset { Normal, Large };
enum class ContrastPreset { Normal, High };

struct DisplaySettings {
    TextSizePreset textSize = TextSizePreset::Normal;
    ContrastPreset contrast = ContrastPreset::Normal;
    bool reducedMotion = false;
    bool operator==(const DisplaySettings&) const = default;
};

inline DisplaySettings& displaySettings() {
    static DisplaySettings settings;
    return settings;
}

inline void setDisplaySettings(const DisplaySettings& settings) {
    displaySettings() = settings;
}

inline bool largeText() { return displaySettings().textSize == TextSizePreset::Large; }
inline bool highContrast() { return displaySettings().contrast == ContrastPreset::High; }
inline bool reducedMotion() { return displaySettings().reducedMotion; }

// Multiplies the type scale for the Large text preset.
inline int typeScale(int base) { return largeText() ? (base * 5) / 4 : base; }
// Motion token: reduced motion collapses transitions to an immediate pose.
inline int motionDurationMs(int base) { return reducedMotion() ? 0 : base; }

inline Rgb surface() { return highContrast() ? Rgb{0, 0, 0} : kSurface; }
inline Rgb surfaceRaised() { return highContrast() ? Rgb{24, 24, 24} : kSurfaceRaised; }
inline Rgb button() { return highContrast() ? Rgb{32, 32, 36} : kButton; }
inline Rgb buttonFocused() { return highContrast() ? Rgb{255, 214, 64} : kButtonFocused; }
inline Rgb shadow() { return kShadow; }
inline Rgb textPrimary() { return highContrast() ? Rgb{255, 255, 255} : kTextPrimary; }
inline Rgb textMuted() { return highContrast() ? Rgb{224, 224, 224} : kTextMuted; }
inline Rgb progress() { return highContrast() ? Rgb{255, 214, 64} : kProgress; }
inline Rgb refusedRow() { return highContrast() ? Rgb{82, 20, 28} : kRefusedRow; }

// WCAG relative luminance and contrast ratio for opaque tokens. Used by tests
// and by paint to pick a readable ink for bright/high-contrast fills.
inline double relativeLuminance(Rgb c) {
    const auto channel = [](std::uint8_t v) {
        const double s = static_cast<double>(v) / 255.0;
        return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b);
}

inline double contrastRatio(Rgb a, Rgb b) {
    const double la = relativeLuminance(a);
    const double lb = relativeLuminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

inline constexpr Rgb kTextOnLight{0x0E, 0x0E, 0x12};
inline constexpr Rgb kTextOnDark{0xFF, 0xFF, 0xFF};

// Returns a readable ink for `background`: `preferred` when it already meets
// 4.5:1, otherwise whichever of dark ink or white has the stronger contrast.
inline Rgb readableOn(Rgb background, Rgb preferred) {
    if (contrastRatio(preferred, background) >= 4.5) return preferred;
    const Rgb light = highContrast() ? kTextOnDark : textPrimary();
    return contrastRatio(light, background) >= contrastRatio(kTextOnLight, background)
               ? light
               : kTextOnLight;
}

inline Rgb focusedText() { return highContrast() ? kTextOnLight : kTextPrimary; }
inline Rgb focusedInk() { return highContrast() ? kTextOnLight : kTextPrimary; }

inline Rgb topBarRest() { return highContrast() ? Rgb{24, 24, 24} : kTopBarRest; }
inline Rgb topBarSelected() { return highContrast() ? Rgb{72, 72, 84} : kTopBarSelected; }
inline Rgb topBarFocused() { return highContrast() ? Rgb{255, 214, 64} : kTopBarFocused; }
inline Rgb topBarNormal() { return highContrast() ? Rgb{24, 24, 24} : kTopBarNormal; }
inline Rgb topBarDimmed() { return highContrast() ? Rgb{0, 0, 0} : kTopBarDimmed; }

} // namespace ui::theme
