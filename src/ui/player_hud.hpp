#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "player/chapter_navigation.hpp"
#include "ui/chapter_menu.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// One immutable playback snapshot for the HUD. An unknown position or duration
// is nullopt, never 0: the timeline and its numbers are drawn only from values
// the session actually observed.
struct PlayerHudModel {
    std::string title;
    std::optional<std::int64_t> positionNs;
    std::optional<std::int64_t> durationNs;
    bool paused = false;
    // The attempt's chapter list; null when the container has none, so the
    // chapter controls are absent rather than disabled-but-visible.
    std::optional<player::ChapterNavigation> chapters;
    // Label of the chapter holding the observed position. Empty shows that
    // chapter's timestamp instead.
    std::string chapterName;
};

// Playback overlay: title, current chapter, timeline and transport. It owns no
// playback and performs no seek: the caller carries the returned result through
// the ordinary session path. Nothing is painted on the root, so the frame stays
// visible around the panel; the caller paints root() only while visible().
class PlayerHud {
public:
    struct Result {
        enum class Kind {
            None,
            TogglePause,
            SeekTo,
            SeekRelative,
            NextChapter,
            PrevChapter,
            OpenChapterMenu,
            Back
        };
        Kind kind = Kind::None;
        // SeekTo target / SeekRelative delta; 0 for every other kind.
        std::int64_t positionNs = 0;
    };

    static constexpr std::int64_t kSeekStepNs = 10'000'000'000LL;
    // Idle time after which the chrome hides itself. The caller drives it with
    // the FrameTime it hands to update(); no clock is read here.
    static constexpr std::chrono::milliseconds kAutoHideDelay{3000};

    // Starts revealed, so playback opens with chrome and hides it after the
    // idle deadline.
    PlayerHud(PlayerHudModel model, FrameTime now);

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    bool visible() const { return visible_; }
    // The open chapter list, or null. The caller paints it over the HUD.
    const ChapterMenu* chapterMenu() const { return menu_ ? &*menu_ : nullptr; }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    // Replaces the model and hides the HUD once it has been idle for
    // kAutoHideDelay. Only keys count as activity, so a per-frame update of an
    // unchanged snapshot still auto-hides.
    void update(PlayerHudModel model, FrameTime now);

    // Hidden: Enter reveals, Back leaves playback. Revealed: Up/Down move
    // between controls, Left/Right seek on the timeline and move focus
    // elsewhere, Enter activates the focused control (on the timeline it
    // dismisses the chrome), Back closes the topmost overlay first.
    Result handleKey(RemoteKey key, FrameTime now);

private:
    bool hasTimeline() const;
    bool hasChapters() const;
    int chapterIndex() const;
    std::string chapterLabel() const;
    int progressWidth() const;
    void openChapterMenu();
    Result activate();
    Result seekRelative(bool forward) const;
    void build();

    PlayerHudModel model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    std::optional<ChapterMenu> menu_;
    FrameTime lastActivity_{};
    bool visible_ = true;
};

} // namespace ui
