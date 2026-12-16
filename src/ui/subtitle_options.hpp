#pragma once

#include <string>
#include <string_view>

#include "player/subtitle_controls.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// What the player knows about the active subtitle renderer: the current
// controls and whether it can honour the style overrides. A renderer that
// cannot (bitmap cues, authored ASS kept untouched) publishes a visible reason
// and those rows are disabled instead of pretending to change pixels.
struct SubtitleOptionsModel {
    player::SubtitleControls controls;
    bool styleSupported = false;
    std::string styleReason = "No subtitle track selected";
};

struct SubtitleOptionsResult {
    enum class Kind { None, Changed, Reset, Back };
    Kind kind = Kind::None;
    player::SubtitleControls controls;
};

// Subtitle options overlay opened from the Subtitles pane: Delay, Size,
// Vertical offset, Background and Reset (P0-9 / owner ruling 7). It owns only
// the control UI; the caller applies the resulting values through the session
// and only persists them once the renderer confirms them.
class SubtitleOptions {
public:
    static constexpr std::string_view kRootId = "subtitle-options-root";
    static constexpr std::string_view kPanelId = "subtitle-options-panel";
    static constexpr std::string_view kTitleId = "subtitle-options-title";
    static constexpr std::string_view kDelayId = "subtitle-delay";
    static constexpr std::string_view kSizeId = "subtitle-size";
    static constexpr std::string_view kOffsetId = "subtitle-offset";
    static constexpr std::string_view kBackgroundId = "subtitle-background";
    static constexpr std::string_view kResetId = "subtitle-reset";

    SubtitleOptions() = default;

    void setModel(const SubtitleOptionsModel& model);
    const SubtitleOptionsModel& model() const { return model_; }
    // Opens on Delay and rebuilds the drawn labels.
    void open();
    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }
    const player::SubtitleControls& controls() const { return model_.controls; }

    SubtitleOptionsResult handleKey(RemoteKey key, FrameTime now);

private:
    bool enabled(std::string_view id) const;
    std::string rowText(std::string_view id) const;
    void build();
    void showRow(std::string_view id, FrameTime now);
    int nextEnabled(int from, int step) const;

    SubtitleOptionsModel model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    bool built_ = false;
};

} // namespace ui
