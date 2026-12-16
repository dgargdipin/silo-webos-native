#include "player/subtitle_controls.hpp"

#include <algorithm>
#include <cstdio>

namespace player {

int SubtitleControls::clampIndex(int index) {
    return std::clamp(index, 0, static_cast<int>(kSizePresetsPx.size()) - 1);
}

int SubtitleControls::clampDelayMs(int delayMs) {
    const int clamped = std::clamp(delayMs, kMinDelayMs, kMaxDelayMs);
    // Steps are 100 ms from zero: rounding keeps the spinner contract even if a
    // caller hands over a value from an older or hand-edited preference.
    const int steps = clamped >= 0 ? (clamped + kDelayStepMs / 2) / kDelayStepMs
                                   : -((-clamped) + kDelayStepMs / 2) / kDelayStepMs;
    return std::clamp(steps * kDelayStepMs, kMinDelayMs, kMaxDelayMs);
}

bool SubtitleControls::normalize() {
    const SubtitleControls before = *this;
    delayMs = clampDelayMs(delayMs);
    sizeIndex = clampIndex(sizeIndex);
    if (offset != SubtitleOffset::Bottom && offset != SubtitleOffset::LowerThird &&
        offset != SubtitleOffset::Top)
        offset = SubtitleOffset::Bottom;
    if (background != SubtitleBackground::Box && background != SubtitleBackground::Shadow &&
        background != SubtitleBackground::None)
        background = SubtitleBackground::Shadow;
    return !(before == *this);
}

int SubtitleControls::sizePx() const {
    return kSizePresetsPx[static_cast<std::size_t>(clampIndex(sizeIndex))];
}

std::string SubtitleControls::delayLabel() const {
    const int ms = clampDelayMs(delayMs);
    if (ms > 0) return "+" + std::to_string(ms) + " ms";
    return std::to_string(ms) + " ms";
}

std::string SubtitleControls::sizeLabel() const {
    return std::to_string(sizePx()) + " px";
}

std::string SubtitleControls::offsetLabel() const {
    switch (offset) {
        case SubtitleOffset::Bottom: return "Bottom";
        case SubtitleOffset::LowerThird: return "Lower third";
        case SubtitleOffset::Top: return "Top";
    }
    return "Bottom";
}

std::string SubtitleControls::backgroundLabel() const {
    switch (background) {
        case SubtitleBackground::Box: return "Box";
        case SubtitleBackground::Shadow: return "Shadow";
        case SubtitleBackground::None: return "None";
    }
    return "Shadow";
}

std::string_view SubtitleControls::offsetName(SubtitleOffset offset) {
    switch (offset) {
        case SubtitleOffset::Bottom: return "bottom";
        case SubtitleOffset::LowerThird: return "lower_third";
        case SubtitleOffset::Top: return "top";
    }
    return "bottom";
}

std::string_view SubtitleControls::backgroundName(SubtitleBackground background) {
    switch (background) {
        case SubtitleBackground::Box: return "box";
        case SubtitleBackground::Shadow: return "shadow";
        case SubtitleBackground::None: return "none";
    }
    return "shadow";
}

std::optional<SubtitleOffset> SubtitleControls::parseOffset(std::string_view name) {
    if (name == "bottom") return SubtitleOffset::Bottom;
    if (name == "lower_third") return SubtitleOffset::LowerThird;
    if (name == "top") return SubtitleOffset::Top;
    return std::nullopt;
}

std::optional<SubtitleBackground> SubtitleControls::parseBackground(std::string_view name) {
    if (name == "box") return SubtitleBackground::Box;
    if (name == "shadow") return SubtitleBackground::Shadow;
    if (name == "none") return SubtitleBackground::None;
    return std::nullopt;
}

} // namespace player
