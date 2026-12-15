#pragma once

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

// Home row geometry (Apple parity spec P0-3): dense poster and thumb cards,
// 40 px rail gap, two caption sizes and the in-art progress bar.
inline constexpr int kHomePosterWidth = 176;
inline constexpr int kHomePosterHeight = 264;
inline constexpr int kHomeThumbWidth = 360;
inline constexpr int kHomeThumbHeight = 200;
inline constexpr int kHomeCardGap = 40;
inline constexpr int kHomeCaptionTitleSize = 24;
inline constexpr int kHomeCaptionSubtitleSize = 20;
inline constexpr int kHomeProgressHeight = 4;
// Row band starts at 50% of the canvas height (spec P0-3).
inline constexpr float kRowBandStartFraction = 0.50f;
inline constexpr int kRowBandStartY = static_cast<int>(kCanvasHeight * kRowBandStartFraction);
// Card focus scale token (ruling 11: focus is scale + lift, not colour alone).
inline constexpr float kFocusScale = 1.05f;

// Colours. Every surface is opaque; the video plane shows through what a
// screen never paints.
inline constexpr Rgb kSurface{18, 18, 22};
inline constexpr Rgb kSurfaceRaised{36, 36, 42};
inline constexpr Rgb kButton{0x24, 0x40, 0x5A};
inline constexpr Rgb kButtonFocused{0x31, 0x54, 0x71};
inline constexpr Rgb kShadow{0x0A, 0x14, 0x1E};
inline constexpr Rgb kTextPrimary{0xE6, 0xEE, 0xF5};
inline constexpr Rgb kTextMuted{0x9A, 0xA6, 0xB2};
inline constexpr Rgb kTrack{44, 44, 50};
inline constexpr Rgb kProgress{0x5A, 0x9F, 0xD4};
// A list row the file cannot play: it carries its reason as text, and the fill
// tells it apart from the rows that can be chosen.
inline constexpr Rgb kRefusedRow{0x3A, 0x1F, 0x24};

} // namespace ui::theme
