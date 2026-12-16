#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace player {

// The five subtitle controls ruled in owner ruling 7 / P0-9. The values are
// the viewer's overrides for one profile edition; a renderer that cannot
// honour a control publishes a reason and the UI disables it instead of
// pretending the change applied.
enum class SubtitleOffset { Bottom = 0, LowerThird = 1, Top = 2 };
enum class SubtitleBackground { Box = 0, Shadow = 1, None = 2 };

struct SubtitleControls {
    // Positive delay displays cues later; bounded like the Apple spinner.
    static constexpr int kMinDelayMs = -10'000;
    static constexpr int kMaxDelayMs = 10'000;
    static constexpr int kDelayStepMs = 100;
    // Five presets at the 1080-line reference; index 1 (48 px) is the
    // built-in style's original size.
    static constexpr std::array<int, 5> kSizePresetsPx = {43, 48, 54, 65, 77};
    static constexpr int kDefaultSizeIndex = 1;

    int delayMs = 0;
    int sizeIndex = kDefaultSizeIndex;
    SubtitleOffset offset = SubtitleOffset::Bottom;
    SubtitleBackground background = SubtitleBackground::Shadow;

    bool operator==(const SubtitleControls&) const = default;

    // Frozen display spelling: "+100 ms" / "0 ms" / "-100 ms".
    std::string delayLabel() const;
    int sizePx() const;
    std::string sizeLabel() const;
    std::string offsetLabel() const;
    std::string backgroundLabel() const;

    // Clamp every field into its supported range. Returns true when anything
    // moved, so a caller can distinguish an accepted value from a clamp.
    bool normalize();
    static int clampIndex(int index);
    static int clampDelayMs(int delayMs);

    // Source-profile persistence spelling (stable, lower-case ASCII).
    static std::string_view offsetName(SubtitleOffset offset);
    static std::string_view backgroundName(SubtitleBackground background);
    static std::optional<SubtitleOffset> parseOffset(std::string_view name);
    static std::optional<SubtitleBackground> parseBackground(std::string_view name);
};

} // namespace player
