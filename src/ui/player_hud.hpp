#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <string_view>

#include "player/chapter_navigation.hpp"
#include "ui/chapter_menu.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/subtitle_options.hpp"
#include "ui/track_menu.hpp"

namespace ui {

class FramePainter;
struct PaintContext;

// Full snapshot of one playback attempt, for opening the HUD or replacing
// everything at once. An unknown position or duration is nullopt, never 0: the
// timeline and its numbers are drawn only from values the session observed.
struct PlayerHudModel {
    std::string title;
    std::optional<std::int64_t> positionNs;
    std::optional<std::int64_t> durationNs;
    bool paused = false;
    // Playback is held by the player (initial fill, cushion refill, seek or
    // track switch): the HUD shows a small informational "Buffering…" notice.
    bool buffering = false;
    // The attempt's chapter list; null when the container has none, so the
    // chapter controls are absent rather than disabled-but-visible.
    std::optional<player::ChapterNavigation> chapters;
    // Label of the chapter holding the observed position, as the container
    // named it (the attempt's chapter entry label, timestamp included). Empty
    // shows that chapter's timestamp instead, so a container that names its
    // chapters is never shown as a bare clock.
    std::string chapterName;
    // Short label when an aired next episode exists (e.g. "S3 E20").
    std::string nextEpisodeLabel;
    // Concise stream technical summary from the live probe (e.g. "4K HDR10 · HEVC · DD+ 5.1").
    std::string streamBadge;
};

// The facts one frame draws, as the caller already holds them. Chapters arrive
// through setChapters() instead, so a per-frame update never copies the list.
// A null position or duration stays nullopt and shows no timeline at all.
struct HudPlaybackState {
    std::string title;
    std::optional<std::int64_t> positionNs;
    std::optional<std::int64_t> durationNs;
    bool paused = false;
    bool buffering = false;
    std::string chapterName;
    std::string nextEpisodeLabel;
    std::string streamBadge;
};

// Playback overlay: title, current chapter, timeline and transport. It owns no
// playback and performs no seek: the caller carries the returned result through
// the ordinary session path. Nothing is painted on the root, so the frame stays
// visible around the panel; the caller paints it through appendTo(), which
// emits nothing at all while the chrome is hidden.
//
// Retained, not rebuilt per frame: the element tree is rebuilt only when the
// structure or a drawn label changes, the clock labels are rewritten in place
// when their digits change, and the progress bar only re-solves its width. A
// warm update allocates nothing.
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
            // A track menu opened. It is a mode of the chrome: the caller has
            // nothing to do beyond noting that the HUD owns the input.
            OpenTrackMenu,
            // The viewer chose a stream; streamIndex names it.
            AudioTrack,
            SubtitleTrack,
            // Subtitles were turned off (streamIndex -1).
            SubtitlesOff,
            // The subtitle options overlay opened from the Subtitles pane.
            SubtitleSettings,
            // The viewer changed one of the subtitle controls, or reset the
            // overrides (resetControls true). `subtitleControls` carries the
            // resulting values; Reset never changes the selected track.
            SubtitleControlsChanged,
            NextEpisode,
            Back
        };
        Kind kind = Kind::None;
        // SeekTo target / SeekRelative delta; 0 for every other kind.
        std::int64_t positionNs = 0;
        // Chosen stream for AudioTrack, SubtitleTrack and SubtitlesOff; -1 for
        // every other kind.
        int streamIndex = -1;
        player::SubtitleControls subtitleControls;
        bool resetControls = false;
    };

    static constexpr std::int64_t kSeekStepNs = 10'000'000'000LL;
    // Idle time after which the chrome hides itself. The caller drives it with
    // the FrameTime it hands to update(); no clock is read here.
    static constexpr std::chrono::milliseconds kAutoHideDelay{5000};
    // Visible local scrub preview: a marker on the rail and a target label.
    // Neither is a focus target nor a media command until OK commits it.
    static constexpr std::string_view kScrubMarkerId = "player-hud-scrub-marker";
    static constexpr std::string_view kScrubPreviewId = "player-hud-scrub-preview";

    // Starts revealed, so playback opens with chrome and hides it after the
    // idle deadline.
    PlayerHud(PlayerHudModel model, FrameTime now);

    const Element& root() const { return root_; }
    // The independent top-centre notice painted while buffering; never part of
    // the focus graph and shown even when the bottom chrome is hidden.
    const Element& bufferingNotice() const { return bufferingNotice_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // The top layer that owns input and the one focus it exposes, or the HUD
    // control when no overlay is open. The underlying HUD focus is suppressed
    // while a sheet/track menu/options/chapter menu is on top.
    bool hasTopLayer() const;
    std::string topLayerName() const;
    std::string activeFocusedId() const;
    std::string underlyingFocusedId() const;
    bool visible() const { return visible_; }
    // Explicit scrub preview: armed on the focused timeline, stepped locally
    // by Left/Right with no media command, committed exactly once by OK, and
    // discarded by Back. No SeekRelative is emitted while arming/previewing.
    bool scrubbing() const { return scrubActive_; }
    std::optional<std::int64_t> scrubPreviewNs() const {
        return scrubActive_ ? scrubPreview_ : std::nullopt;
    }
    // How many pixels captions should lift upward to stay clear of the HUD.
    int subtitleLiftPx() const;
    // The open chapter list, or null. The caller paints it over the HUD.
    const ChapterMenu* chapterMenu() const { return menu_ ? &*menu_ : nullptr; }
    // The open track menu, or null. appendTo() paints it over the chrome, so a
    // caller only reads it to inspect what the viewer sees.
    const TrackMenu* trackMenu() const { return trackMenuOpen_ ? &trackMenu_ : nullptr; }
    // The open subtitle options overlay, or null.
    const SubtitleOptions* subtitleOptions() const {
        return subtitleOptionsOpen_ && subtitleOptions_ ? &*subtitleOptions_ : nullptr;
    }
    FocusPose pose(std::string_view id, FrameTime now) const;

    // Replaces the model and hides the HUD once it has been idle for
    // kAutoHideDelay. Only keys count as activity, so a per-frame update of an
    // unchanged snapshot still auto-hides.
    void update(PlayerHudModel model, FrameTime now);

    // Per-frame form: applies the observed facts, rewrites the clock labels only
    // when their digits change, moves the progress bar in place, and hides the
    // chrome on the idle deadline. Rebuilds the tree only on a structural change
    // (timeline appearing, a chapter boundary crossing, title or play state).
    void updatePlayback(const HudPlaybackState& state, FrameTime now);

    // The attempt's chapter list; null when the container has none. One shared
    // list, so a per-frame update never copies it. A list with the same entries
    // is not a change and moves no focus.
    void setChapters(std::shared_ptr<const player::ChapterNavigation> chapters);

    // The rows of one track menu, as the probe published them. This is a fact
    // update, not a per-frame call: the same rows again are not a change, and
    // an open menu follows them without moving focus. A kind with no rows has
    // no control and no menu, so a file that carries no subtitle stream never
    // offers to turn subtitles on.
    void setTrackModel(TrackMenuModel model);
    // Opens one chooser as the chrome's active overlay, without navigating to
    // the transport control first (the start decision asks for a track before
    // anything plays). False, changing nothing, when the file carries no such
    // stream: an overlay that did not open is never reported.
    bool openTrackMenu(TrackMenuModel::Kind kind);
    // Supplies the current values/capabilities drawn by the options overlay.
    void setSubtitleOptionsModel(const SubtitleOptionsModel& model);
    bool openSubtitleOptions();

    // Appends what the chrome contributes to a frame: nothing while hidden, and
    // never a per-pixel expansion of text.
    void appendTo(FramePainter& painter, const PaintContext& context) const;

    // Hidden: Enter reveals, Back leaves playback. Revealed: Up/Down move
    // between controls, Left/Right seek on the timeline and move focus
    // elsewhere, Enter activates the focused control (on the timeline it
    // dismisses the chrome), Back closes the topmost overlay first.
    Result handleKey(RemoteKey key, FrameTime now);

private:
    bool hasTimeline() const;
    // A timeline needs an observed duration; once a verified position has drawn
    // it, it stays for the attempt.
    bool timelineWanted(const HudPlaybackState& state) const;
    bool hasChapters() const;
    int chapterIndex() const;
    std::string chapterLabel() const;
    // First chapter starting after the observed position, -1 when there is
    // none or the time to it is under a second (that would read as 0:00:00).
    int nextChapterIndex(const HudPlaybackState& state) const;
    std::string nextChapterLabel() const;
    void updateChapterLabels();
    int progressWidth() const;
    void solveHudLayout();
    void placeChapterTicks();
    void openChapterMenu();
    bool hasAudioTracks() const;
    bool hasSubtitleTracks() const;
    Result activate();
    Result seekRelative(bool forward) const;
    void build();
    void buildBufferingNotice();
    void buildFormatBadge();
    void rebuild(FrameTime now);
    bool structuralChange(const HudPlaybackState& state) const;
    void updateClockLabels();
    void updateProgress();
    bool beginScrub();
    void clearScrub();
    void updateScrubPreview(bool forward);
    void updateScrubElements();

    HudPlaybackState state_;
    std::shared_ptr<const player::ChapterNavigation> chapters_;
    Element root_;
    Element bufferingNotice_;
    Element formatBadge_;
    FrameTime openedAt_{};
    bool hasOpenedAt_ = false;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    std::optional<ChapterMenu> menu_;
    // Retained rather than re-created per opening: a warmed menu open and close
    // allocates nothing.
    TrackMenu trackMenu_;
    TrackMenuModel audioTracks_;
    TrackMenuModel subtitleTracks_;
    bool trackMenuOpen_ = false;
    // Retained options overlay: the model follows the session every frame.
    std::optional<SubtitleOptions> subtitleOptions_;
    bool subtitleOptionsOpen_ = false;
    // One tick id per chapter start (rebuilt only with the tree), so a warm
    // progress update places ticks without allocating a string.
    std::vector<std::string> tickIds_;
    FrameTime lastActivity_{};
    // The frame being painted, so the track menu's focus eases with it.
    FrameTime frameTime_{};
    std::int64_t elapsedSecond_ = -1;
    int progressPx_ = -1;
    // A timeline that has been drawn once keeps its geometry and its focus
    // while a seek is pending, when no position is verified.
    bool timelineShown_ = false;
    // Second shown on the next-chapter countdown, so a warm update rewrites it
    // only when the drawn digits change.
    std::int64_t drawnRemainingSecond_ = -1;
    bool visible_ = true;
    // Local preview target while scrub mode is armed; never sent as a seek
    // until OK commits it.
    bool scrubActive_ = false;
    std::optional<std::int64_t> scrubPreview_;
    // Target of a just-issued hidden-HUD ±10s skip so immediate follow-up
    // Left/Right presses arm scrub smoothly while that skip is in flight.
    std::optional<std::int64_t> pendingSkipTargetNs_;
};

} // namespace ui
