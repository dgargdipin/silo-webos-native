#include "ui/player_hud.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include "ui/layout.hpp"
#include "ui/shell_paint.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kCanvasWidth = theme::kCanvasWidth;
constexpr int kCanvasHeight = theme::kCanvasHeight;
constexpr int kSafeX = theme::kSafeMargin;
// The panel hugs the bottom of the frame: the top of the canvas keeps the
// video unobstructed.
constexpr int kPanelBottom = 46;
constexpr int kPanelPadding = 0;
constexpr int kPanelGap = 14;
constexpr int kTitleHeight = 50;
constexpr int kSubtitleHeight = 26;
constexpr int kChapterHeight = theme::kTextBody;
constexpr int kTimelineHeight = 28;
constexpr int kTrackBarHeight = 6;
constexpr int kPlayheadSize = 18;
constexpr int kTimelineGap = 12;
constexpr int kTimelineLabelWidth = 140;
constexpr int kContentWidth = kCanvasWidth - 2 * kSafeX;
constexpr int kTrackWidth = kContentWidth;
constexpr int kTransportHeight = 52;
constexpr int kButtonWidth = 128;
constexpr int kCircleButtonSize = 52;
constexpr int kChaptersButtonWidth = 152;
constexpr int kNextEpisodeButtonWidth = 212;
constexpr int kScrimTopY = 560;
constexpr Rgb kPanelColor = Rgb{4, 5, 8};
constexpr Rgb kTrackColor = theme::kTrack;
constexpr Rgb kProgressColor = Rgb{255, 255, 255};
constexpr std::chrono::milliseconds kFormatBadgeDuration{4000};

constexpr std::string_view kRootId = "player-hud-root";
constexpr std::string_view kPanelId = "player-hud-panel";
constexpr std::string_view kTrackId = "player-hud-track";
constexpr std::string_view kSkipBackId = "player-hud-skip-back";
constexpr std::string_view kSkipForwardId = "player-hud-skip-forward";
constexpr std::string_view kPlayId = "player-hud-play";
constexpr std::string_view kPrevId = "player-hud-chapter-prev";
constexpr std::string_view kNextId = "player-hud-chapter-next";
constexpr std::string_view kChaptersId = "player-hud-chapters";
constexpr std::string_view kAudioId = "player-hud-audio";
constexpr std::string_view kSubtitlesId = "player-hud-subtitles";
constexpr std::string_view kNextEpisodeId = "player-hud-next-ep";
constexpr std::string_view kElapsedId = "player-hud-elapsed";
constexpr std::string_view kDurationId = "player-hud-duration";
constexpr std::string_view kProgressId = "player-hud-progress";
constexpr std::string_view kTickPrefix = "player-hud-chapter-tick-";
constexpr std::string_view kChapterId = "player-hud-chapter";
constexpr std::string_view kNextChapterId = "player-hud-next-chapter";
constexpr std::string_view kBufferingRootId = "player-hud-buffering-root";
constexpr std::string_view kBufferingId = "player-hud-buffering";
constexpr int kBufferingWidth = 320;
constexpr int kBufferingHeight = 64;
constexpr int kScrubMarkerSize = 20;
// Compact floating timestamp pill centered above the scrub knob; wide enough
// for "1:23:45" even under Large text without clipping (F102).
constexpr int kScrubLabelWidth = 176;
constexpr int kScrubLabelHeight = 40;
// Top-centre band: the panel lives at the bottom and forced subtitles are
// normally bottom-anchored, so the notice sits clear of both. No subtitle rect
// is consulted here; if a subtitle ever occupies this band, it is the one place
// the notice could overlap.
constexpr int kBufferingTop = 48;
constexpr std::int64_t kSecondNs = 1'000'000'000LL;

// A timeline exists only from values the session observed: an unknown
// position or duration, or a position outside the duration, draws nothing.
bool timelineKnown(const HudPlaybackState& state) {
    if (!state.positionNs || !state.durationNs) return false;
    return *state.durationNs > 0 && *state.positionNs >= 0 &&
           *state.positionNs <= *state.durationNs;
}

Element label(std::string id, std::string text, int basePx, TextRole role = TextRole::Body,
              bool wrap = false, int maxLines = 1, int boxBase = 0) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    const int box = boxBase > 0 ? boxBase : basePx;
    e.style.height = AxisSize{theme::typeScale(box)};
    e.style.text = theme::roleStyle(role, basePx, wrap, maxLines);
    return e;
}

Element button(std::string_view id, std::string text, int width, int height,
               IconKind icon = IconKind::None, bool circle = false) {
    Element e;
    e.type = ElementType::Button;
    e.id = id;
    if (!text.empty() || circle) {
        e.style.centered = true;
        e.style.decoration = Decoration::Glass;
        e.style.radius = height / 2;
        e.style.background = Rgb{255, 255, 255};
        e.style.opacity = 36;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 52;
        e.style.borderWidth = 1;
    }
    e.style.icon = icon;
    e.style.iconSize = circle ? 22 : 18;
    e.text = circle ? std::string() : std::move(text);
    if (e.id == kPrevId) e.displayText = "Previous";
    if (e.id == kNextId) e.displayText = "Next";
    e.focusable = true;
    e.style.width = AxisSize{circle ? height : width};
    e.style.height = AxisSize{height};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
    return e;
}

std::string chapterTitle(std::string value) {
    const auto sep = value.find(" - ");
    if (sep != std::string::npos && value.substr(0, sep).find_first_not_of("0123456789:") == std::string::npos)
        value.erase(0, sep + 3);
    return value;
}

std::string upNext(std::string value) {
    if (value.starts_with("Next: ")) value.erase(0, 6);
    value = chapterTitle(value);
    const auto time = value.rfind(" (");
    if (time != std::string::npos && value.ends_with(" left)")) {
        value.resize(value.size()-6);
        value.replace(time, value.compare(time, 4, " (0:") == 0 ? 4 : 2, "  ·  ");
    }
    return "Up next  ·  " + value;
}

std::string remainingLabel(const HudPlaybackState& state) {
    if (!state.durationNs || *state.durationNs <= 0) return {};
    if (state.positionNs && *state.positionNs >= 0 && *state.positionNs <= *state.durationNs) {
        const std::int64_t rem = std::max<std::int64_t>(0, *state.durationNs - *state.positionNs);
        return "-" + player::chapterTimestampLabel(rem);
    }
    return player::chapterTimestampLabel(*state.durationNs);
}

} // namespace

PlayerHud::PlayerHud(PlayerHudModel model, FrameTime now)
    : lastActivity_(now), frameTime_(now), openedAt_(now), hasOpenedAt_(true) {
    state_.title = std::move(model.title);
    state_.positionNs = model.positionNs;
    state_.durationNs = model.durationNs;
    state_.paused = model.paused;
    state_.buffering = model.buffering;
    state_.chapterName = std::move(model.chapterName);
    state_.nextEpisodeLabel = std::move(model.nextEpisodeLabel);
    state_.streamBadge = std::move(model.streamBadge);
    if (model.chapters)
        chapters_ = std::make_shared<const player::ChapterNavigation>(std::move(*model.chapters));
    build();
    buildBufferingNotice();
    buildFormatBadge();
    bufferingNotice_.style.visible = state_.buffering;
    solveLayout(bufferingNotice_, LayoutConstraints{kCanvasWidth, kCanvasHeight});
    // The initial focus is lifted like any other, so exactly one control reads
    // as focused from the first painted frame.
    animator_.retarget(focus_.focusedId(), now);
}

int PlayerHud::subtitleLiftPx() const {
    if (!visible_) return 0;
    return trackMenuOpen_ ? 248 : 228;
}

bool PlayerHud::hasTimeline() const { return timelineWanted(state_); }

bool PlayerHud::timelineWanted(const HudPlaybackState& state) const {
    if (!state.durationNs || *state.durationNs <= 0) return false;
    // Once a verified position has drawn the timeline, a pending seek removes
    // the position but not the geometry: the timeline keeps focus, so the next
    // Right seeks again instead of moving focus off it.
    return timelineShown_ || timelineKnown(state);
}

bool PlayerHud::hasChapters() const { return chapters_ && !chapters_->empty(); }

bool PlayerHud::hasAudioTracks() const { return !audioTracks_.rows.empty(); }

bool PlayerHud::hasSubtitleTracks() const { return !subtitleTracks_.rows.empty(); }

int PlayerHud::chapterIndex() const {
    if (!hasChapters() || !state_.positionNs) return -1;
    return chapters_->currentIndex(*state_.positionNs);
}

std::string PlayerHud::chapterLabel() const {
    if (!state_.chapterName.empty()) return state_.chapterName;
    const int index = chapterIndex();
    if (index < 0) return {};
    return player::chapterTimestampLabel(chapters_->entries()[index].startNs);
}

int PlayerHud::nextChapterIndex(const HudPlaybackState& state) const {
    if (!hasChapters() || !state.positionNs) return -1;
    const int next = chapters_->nextIndex(*state.positionNs);
    if (next < 0) return -1;
    // Under a second to go floors to 0:00:00, so there is nothing to draw.
    return chapters_->entries()[next].startNs - *state.positionNs >= kSecondNs ? next : -1;
}

std::string PlayerHud::nextChapterLabel() const {
    const int next = nextChapterIndex(state_);
    if (next < 0) return {};
    const player::ChapterEntry& entry = chapters_->entries()[next];
    return "Next: " + entry.label + " (" +
           player::chapterTimestampLabel(entry.startNs - *state_.positionNs) + " left)";
}

int PlayerHud::progressWidth() const {
    const double fraction = double(*state_.positionNs) / double(*state_.durationNs);
    return int(std::lround(std::clamp(fraction, 0.0, 1.0) * kTrackWidth));
}

void PlayerHud::solveHudLayout() {
    solveLayout(root_, LayoutConstraints{kCanvasWidth, kCanvasHeight});
    placeChapterTicks();
    if (scrubActive_) updateScrubElements();
}

FocusPose PlayerHud::pose(std::string_view id, FrameTime now) const {
    // While a sheet/menu/options layer is on top, the chrome underneath keeps
    // no lifted focus pose: exactly one visible focus indicator remains.
    if (hasTopLayer()) return FocusPose{};
    // The full-width scrub rail never lifts or stretches horizontally past the
    // timecode margins; ShellPainter thickens the rail and enlarges the
    // playhead knob in place when focused.
    if (id == kTrackId) return FocusPose{};
    return animator_.pose(id, now);
}

bool PlayerHud::hasTopLayer() const {
    return trackMenuOpen_ || subtitleOptionsOpen_ || menu_.has_value();
}

std::string PlayerHud::topLayerName() const {
    if (trackMenuOpen_)
        return trackMenu_.model().kind == TrackMenuModel::Kind::Audio ? "audio" : "subtitles";
    if (subtitleOptionsOpen_ && subtitleOptions_) return "subtitle-options";
    if (menu_) return "chapters";
    return "none";
}

std::string PlayerHud::activeFocusedId() const {
    if (!visible_) return {};
    if (trackMenuOpen_) return trackMenu_.focusedId();
    if (subtitleOptionsOpen_ && subtitleOptions_) return subtitleOptions_->focusedId();
    if (menu_) return menu_->focusedId();
    return focus_.focusedId();
}

std::string PlayerHud::underlyingFocusedId() const {
    if (!visible_ || hasTopLayer()) return {};
    return focus_.focusedId();
}

bool PlayerHud::beginScrub() {
    const auto basePos = state_.positionNs ? state_.positionNs : pendingSkipTargetNs_;
    if (!hasTimeline() || !state_.durationNs || *state_.durationNs <= 0 || !basePos)
        return false;
    scrubActive_ = true;
    scrubPreview_ = std::clamp(*basePos, std::int64_t{0}, *state_.durationNs);
    pendingSkipTargetNs_.reset();
    updateScrubElements();
    return true;
}

void PlayerHud::clearScrub() {
    if (!scrubActive_ && !scrubPreview_) return;
    scrubActive_ = false;
    scrubPreview_.reset();
    updateScrubElements();
}

void PlayerHud::updateScrubPreview(bool forward) {
    if (!scrubActive_ || !scrubPreview_ || !state_.durationNs || *state_.durationNs <= 0) return;
    const std::int64_t raw =
        forward ? *scrubPreview_ + kSeekStepNs : *scrubPreview_ - kSeekStepNs;
    scrubPreview_ = std::clamp(raw, std::int64_t{0}, *state_.durationNs);
    updateScrubElements();
}

void PlayerHud::updateScrubElements() {
    Element* marker = findElement(root_, kScrubMarkerId);
    Element* label = findElement(root_, kScrubPreviewId);
    const bool show = scrubActive_ && scrubPreview_ && hasTimeline() && state_.durationNs &&
                      *state_.durationNs > 0;
    if (Element* nextChap = findElement(root_, kNextChapterId)) {
        nextChap->style.visible = !show;
        if (show) nextChap->visible = false;
    }
    if (marker) {
        marker->style.visible = show;
        if (!show) marker->visible = false;
    }
    if (label) {
        label->style.visible = show;
        if (!show) {
            label->visible = false;
            label->text.clear();
            label->displayText.clear();
        }
    }
    if (!show) return;
    const Element* track = findElement(root_, kTrackId);
    if (!track) return;
    const Rect fullClip{0, 0, kCanvasWidth, kCanvasHeight};
    const double fraction =
        std::clamp(double(*scrubPreview_) / double(*state_.durationNs), 0.0, 1.0);
    const int at = track->rect.x + int(std::lround(fraction * double(track->rect.w)));
    const int markerX = std::clamp(at - kScrubMarkerSize / 2, track->rect.x - kScrubMarkerSize / 2,
                                   track->rect.x + track->rect.w - kScrubMarkerSize / 2);
    const int markerY = track->rect.y + (track->rect.h - kScrubMarkerSize) / 2;
    if (marker) {
        marker->rect = Rect{markerX, markerY, kScrubMarkerSize, kScrubMarkerSize};
        marker->clip = fullClip;
        marker->visible = track->visible && marker->style.visible;
    }
    if (label) {
        const std::string stamp = player::chapterTimestampLabel(*scrubPreview_);
        const std::string text = "Preview " + stamp;
        if (label->text != text) label->text = text;
        if (label->displayText != stamp) label->displayText = stamp;
        const int pillW = theme::largeText() ? 220 : kScrubLabelWidth;
        const int pillH = theme::typeScale(kScrubLabelHeight);
        const int x = std::clamp(at - pillW / 2, kSafeX, kCanvasWidth - kSafeX - pillW);
        const int y = std::max(8, markerY - pillH - 12);
        label->rect = Rect{x, y, pillW, pillH};
        label->clip = fullClip;
        label->visible = track->visible && label->style.visible;
    }
}

void PlayerHud::placeChapterTicks() {
    if (!hasTimeline() || !state_.durationNs || *state_.durationNs <= 0) return;
    const Element* track = findElement(root_, kTrackId);
    if (!track) return;
    const Rect fullClip{0, 0, kCanvasWidth, kCanvasHeight};
    if (Element* playhead = findElement(root_, "player-hud-playhead")) {
        if (state_.positionNs) {
            const int px = progressWidth();
            const int cx = track->rect.x + std::clamp(px, 0, std::max(0, track->rect.w));
            playhead->rect = Rect{cx - kPlayheadSize / 2,
                                  track->rect.y + (track->rect.h - kPlayheadSize) / 2,
                                  kPlayheadSize, kPlayheadSize};
            playhead->clip = fullClip;
            playhead->visible = track->visible && playhead->style.visible;
        } else {
            playhead->visible = false;
        }
    }
    if (!hasChapters()) return;
    const std::int64_t duration = *state_.durationNs;
    const std::vector<player::ChapterEntry>& entries = chapters_->entries();
    for (std::size_t i = 0; i < tickIds_.size() && i < entries.size(); ++i) {
        Element* tick = findElement(root_, tickIds_[i]);
        if (!tick) continue;
        const std::int64_t start = std::clamp<std::int64_t>(entries[i].startNs, 0, duration);
        int x = track->rect.x + int(std::lround(double(start) / double(duration) *
                                               double(track->rect.w)));
        x = std::clamp(x, track->rect.x, std::max(track->rect.x, track->rect.x + track->rect.w - 2));
        tick->rect = Rect{x, track->rect.y, 2, track->rect.h};
        tick->visible = track->visible && tick->style.visible;
    }
}

void PlayerHud::build() {
    const bool timeline = hasTimeline();
    const bool chapters = hasChapters();
    const std::string chapter = chapters ? chapterLabel() : std::string();
    const int next = nextChapterIndex(state_);

    // Split "Show Name — S3 E18 · Episode Title" into Apple TV's two-line open
    // header: episode eyebrow above bold title (IMG_8726 00:00).
    constexpr std::string_view kEmDashSep = " \xE2\x80\x94 ";
    std::string mainTitle = state_.title;
    std::string subTitle;
    if (const std::size_t sep = state_.title.find(kEmDashSep); sep != std::string::npos) {
        mainTitle = state_.title.substr(0, sep);
        subTitle = state_.title.substr(sep + kEmDashSep.size());
    }
    if (!chapter.empty()) {
        if (!subTitle.empty()) subTitle += "  \xC2\xB7  ";
        subTitle += chapter;
    }

    int panelContentH = theme::typeScale(kTitleHeight);
    if (!subTitle.empty()) panelContentH += 4 + theme::typeScale(kSubtitleHeight);
    if (next >= 0) panelContentH += kPanelGap + theme::typeScale(kChapterHeight);
    if (timeline) panelContentH += kPanelGap + kTimelineHeight + 6 + 22;
    panelContentH += kPanelGap + kTransportHeight;
    const int panelHeight = panelContentH;
    const int panelTop = std::max(0, kCanvasHeight - kPanelBottom - panelHeight);

    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, panelTop, kSafeX, kPanelBottom};

    // Open cinema vignette scrim — no opaque rectangular box around the HUD.
    Element panel;
    panel.id = std::string(kPanelId);
    panel.style.flow = Flow::Column;
    panel.style.gap = kPanelGap;
    panel.style.background = kPanelColor;
    panel.style.opacity = 0;

    Element titleBlock;
    titleBlock.id = "player-hud-title-block";
    titleBlock.style.flow = Flow::Column;
    titleBlock.style.gap = 4;
    if (!subTitle.empty()) {
        Element sub = label(std::string(kChapterId), subTitle, 20, TextRole::Body, false, 1,
                            kSubtitleHeight);
        if (!chapter.empty())
            sub.displayText = subTitle.substr(0, subTitle.size()-chapter.size()) + chapterTitle(chapter);
        sub.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 20);
        sub.style.text.color = Rgb{228, 232, 240};
        titleBlock.children.push_back(std::move(sub));
    }
    Element hudTitle =
        label("player-hud-title", mainTitle, 44, TextRole::Heading, false, 1, kTitleHeight);
    hudTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 44);
    hudTitle.style.text.color = Rgb{252, 252, 255};
    titleBlock.children.push_back(std::move(hudTitle));
    panel.children.push_back(std::move(titleBlock));
    if (next >= 0) {
        panel.children.push_back(
            label(std::string(kNextChapterId), nextChapterLabel(), 20, TextRole::Caption));
        auto& nextLabel = panel.children.back();
        nextLabel.displayText = upNext(nextLabel.text);
        nextLabel.style.text.color = Rgb{201, 205, 214};
        drawnRemainingSecond_ =
            (chapters_->entries()[next].startNs - *state_.positionNs) / kSecondNs;
    }

    // Focus order: transport pills left, circular Subtitles/Audio buttons right.
    std::vector<std::string> leftControls;
    leftControls.push_back(std::string(kSkipBackId));
    leftControls.push_back(std::string(kPlayId));
    leftControls.push_back(std::string(kSkipForwardId));
    if (chapters) leftControls.push_back(std::string(kPrevId));
    if (chapters && state_.positionNs && chapters_->nextIndex(*state_.positionNs) >= 0)
        leftControls.push_back(std::string(kNextId));
    if (chapters) leftControls.push_back(std::string(kChaptersId));
    if (!state_.nextEpisodeLabel.empty()) leftControls.push_back(std::string(kNextEpisodeId));

    std::vector<std::string> rightControls;
    if (hasAudioTracks()) rightControls.push_back(std::string(kAudioId));
    if (hasSubtitleTracks()) rightControls.push_back(std::string(kSubtitlesId));

    std::vector<std::string> transport = leftControls;
    transport.insert(transport.end(), rightControls.begin(), rightControls.end());

    progressPx_ = 0;
    tickIds_.clear();
    if (timeline) {
        timelineShown_ = true;
        progressPx_ = state_.positionNs ? progressWidth() : 0;
        elapsedSecond_ = state_.positionNs ? *state_.positionNs / kSecondNs : -1;
        Element timelineCol;
        timelineCol.id = "player-hud-timeline";
        timelineCol.style.flow = Flow::Column;
        timelineCol.style.gap = 6;

        Element trackSlot;
        trackSlot.id = "player-hud-track-slot";
        trackSlot.style.flow = Flow::Column;
        trackSlot.style.width = AxisSize{kTrackWidth};
        trackSlot.style.height = AxisSize{kTimelineHeight};
        const int barPadY = (kTimelineHeight - kTrackBarHeight) / 2;
        trackSlot.style.padding = Insets{0, barPadY, 0, barPadY};

        Element track = button(kTrackId, {}, kTrackWidth, kTrackBarHeight);
        track.style.background = Rgb{255, 255, 255};
        track.style.opacity = 72;
        track.style.radius = kTrackBarHeight / 2;
        Element fill;
        fill.id = std::string(kProgressId);
        fill.style.width = AxisSize{progressPx_};
        fill.style.height = AxisSize{kTrackBarHeight};
        fill.style.radius = kTrackBarHeight / 2;
        fill.style.background = kProgressColor;
        track.children.push_back(std::move(fill));
        tickIds_.clear();
        if (chapters) {
            const std::vector<player::ChapterEntry>& entries = chapters_->entries();
            tickIds_.reserve(entries.size());
            for (std::size_t i = 0; i < entries.size(); ++i) {
                std::string id = std::string(kTickPrefix) + std::to_string(i);
                Element tick;
                tick.type = ElementType::Container;
                tick.id = id;
                tick.focusable = false;
                tick.style.width = AxisSize{2};
                tick.style.height = AxisSize{kTrackBarHeight};
                tick.style.background = Rgb{18, 20, 26};
                tick.style.opacity = 150;
                track.children.push_back(std::move(tick));
                tickIds_.push_back(std::move(id));
            }
        }
        trackSlot.children.push_back(std::move(track));
        timelineCol.children.push_back(std::move(trackSlot));

        // Timecodes cleanly below the scrub rail: elapsed left, -remaining right.
        Element times;
        times.id = "player-hud-times";
        times.style.flow = Flow::Row;
        times.style.height = AxisSize{22};
        Element elapsed = label(std::string(kElapsedId),
                                state_.positionNs ? player::chapterTimestampLabel(*state_.positionNs)
                                                  : std::string(),
                                18, TextRole::Caption, false, 1, 22);
        elapsed.style.width = AxisSize{kTimelineLabelWidth};
        elapsed.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 18);
        elapsed.style.text.color = Rgb{232, 236, 244};
        Element spacer;
        spacer.id = "player-hud-times-spacer";
        spacer.style.width = AxisSize{kTrackWidth - 2 * kTimelineLabelWidth};
        spacer.style.height = AxisSize{22};
        Element remaining = label(std::string(kDurationId), remainingLabel(state_),
                                  18, TextRole::Caption, false, 1, 22);
        remaining.style.width = AxisSize{kTimelineLabelWidth};
        remaining.style.alignRight = true;
        remaining.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 18);
        remaining.style.text.color = Rgb{232, 236, 244};
        times.children.push_back(std::move(elapsed));
        times.children.push_back(std::move(spacer));
        times.children.push_back(std::move(remaining));
        timelineCol.children.push_back(std::move(times));

        panel.children.push_back(std::move(timelineCol));
    }

    Element bar;
    bar.id = "player-hud-transport";
    bar.style.flow = Flow::Row;
    bar.style.gap = kTimelineGap;
    bar.style.height = AxisSize{kTransportHeight};
    int usedLeftW = 0;
    const auto addLeft = [&](Element e, int w) {
        if (usedLeftW > 0) usedLeftW += kTimelineGap;
        usedLeftW += w;
        bar.children.push_back(std::move(e));
    };
    for (const std::string& id : leftControls) {
        if (id == kSkipBackId) {
            addLeft(button(kSkipBackId, "-10s", kButtonWidth, kTransportHeight, IconKind::SkipBack), kButtonWidth);
        } else if (id == kSkipForwardId) {
            addLeft(button(kSkipForwardId, "+10s", kButtonWidth, kTransportHeight, IconKind::SkipForward), kButtonWidth);
        } else if (id == kPlayId) {
            addLeft(button(kPlayId, state_.paused ? "Play" : "Pause", kButtonWidth,
                           kTransportHeight, state_.paused ? IconKind::Play : IconKind::Pause), kButtonWidth);
        } else if (id == kPrevId) {
            addLeft(button(kPrevId, "Prev ch", kButtonWidth, kTransportHeight, IconKind::PrevChapter), kButtonWidth);
        } else if (id == kNextId) {
            addLeft(button(kNextId, "Next ch", kButtonWidth, kTransportHeight, IconKind::NextChapter), kButtonWidth);
        } else if (id == kChaptersId) {
            addLeft(button(kChaptersId, "Chapters", kChaptersButtonWidth, kTransportHeight, IconKind::Chapters), kChaptersButtonWidth);
        } else if (id == kNextEpisodeId) {
            std::string nextText = "Next \xC2\xB7 " + state_.nextEpisodeLabel;
            Element nextBtn = button(kNextEpisodeId, std::move(nextText), kNextEpisodeButtonWidth,
                                     kTransportHeight, IconKind::NextChapter);
            nextBtn.style.background = Rgb{68, 128, 255};
            nextBtn.style.opacity = 96;
            nextBtn.style.borderColor = Rgb{188, 214, 255};
            nextBtn.style.borderAlpha = 96;
            addLeft(std::move(nextBtn), kNextEpisodeButtonWidth);
        }
    }
    if (!rightControls.empty()) {
        const int rightW = int(rightControls.size()) * kCircleButtonSize +
                           int(rightControls.size() - 1) * kTimelineGap;
        const int gapW = std::max(0, kContentWidth - usedLeftW - rightW - 2 * kTimelineGap);
        Element gap;
        gap.id = "player-hud-transport-spacer";
        gap.style.width = AxisSize{gapW};
        gap.style.height = AxisSize{kTransportHeight};
        bar.children.push_back(std::move(gap));
        for (const std::string& id : rightControls) {
            if (id == kAudioId) {
                bar.children.push_back(
                    button(kAudioId, {}, kCircleButtonSize, kCircleButtonSize, IconKind::Audio, true));
            } else if (id == kSubtitlesId) {
                bar.children.push_back(
                    button(kSubtitlesId, {}, kCircleButtonSize, kCircleButtonSize, IconKind::Subtitles, true));
            }
        }
    }
    panel.children.push_back(std::move(bar));
    root_.children.push_back(std::move(panel));

    // Floating timeline overlays live directly under root_ (full 1920x1080
    // clip) with 0x0 flow size so they paint cleanly over the 6px track bar
    // without ever getting clipped by track->clip.
    if (timeline) {
        Element playhead;
        playhead.type = ElementType::Container;
        playhead.id = "player-hud-playhead";
        playhead.focusable = false;
        playhead.style.width = AxisSize{0};
        playhead.style.height = AxisSize{0};
        playhead.style.radius = kPlayheadSize / 2;
        playhead.style.background = Rgb{255, 255, 255};
        root_.children.push_back(std::move(playhead));

        Element marker;
        marker.type = ElementType::Container;
        marker.id = std::string(kScrubMarkerId);
        marker.focusable = false;
        marker.style.width = AxisSize{0};
        marker.style.height = AxisSize{0};
        marker.style.radius = kScrubMarkerSize / 2;
        marker.style.background = Rgb{66, 152, 255};
        marker.style.opacity = 255;
        marker.style.borderColor = Rgb{255, 255, 255};
        marker.style.borderAlpha = 240;
        marker.style.borderWidth = 2;
        marker.style.visible = false;
        root_.children.push_back(std::move(marker));

        Element preview =
            label(std::string(kScrubPreviewId), {}, 22, TextRole::Caption, false, 1, 0);
        preview.focusable = false;
        preview.style.centered = true;
        preview.style.decoration = Decoration::Glass;
        preview.style.width = AxisSize{0};
        preview.style.height = AxisSize{0};
        preview.style.radius = kScrubLabelHeight / 2;
        preview.style.background = Rgb{20, 24, 34};
        preview.style.opacity = 244;
        preview.style.borderColor = Rgb{255, 255, 255};
        preview.style.borderAlpha = 140;
        preview.style.borderWidth = 1;
        preview.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 22);
        preview.style.text.color = Rgb{255, 255, 255};
        preview.style.visible = false;
        root_.children.push_back(std::move(preview));
    }

    // The panel is solved first: focus resolves against the laid-out tree.
    solveHudLayout();

    std::vector<std::string> order;
    if (timeline) order.push_back(std::string(kTrackId));
    order.insert(order.end(), transport.begin(), transport.end());

    graph_ = FocusGraph{};
    graph_.landingOrder.push_back(std::string(kPlayId));
    if (timeline) graph_.landingOrder.push_back(std::string(kTrackId));
    for (std::size_t i = 0; i < order.size(); ++i) {
        Neighbors neighbors;
        if (i > 0) neighbors.up = order[i - 1];
        if (i + 1 < order.size()) neighbors.down = order[i + 1];
        const auto inTransport = std::find(transport.begin(), transport.end(), order[i]);
        if (inTransport != transport.end()) {
            const std::size_t at = std::size_t(inTransport - transport.begin());
            if (at > 0) neighbors.left = transport[at - 1];
            if (at + 1 < transport.size()) neighbors.right = transport[at + 1];
        }
        graph_.neighbors[order[i]] = std::move(neighbors);
    }
    focus_.restore(root_, graph_, focus_.focusedId());
}

void PlayerHud::buildBufferingNotice() {
    bufferingNotice_ = Element{};
    bufferingNotice_.id = std::string(kBufferingRootId);
    bufferingNotice_.style.flow = Flow::Column;
    const int side = (kCanvasWidth - kBufferingWidth) / 2;
    bufferingNotice_.style.padding =
        Insets{side, kBufferingTop, side, kCanvasHeight - kBufferingTop - kBufferingHeight};
    Element notice;
    notice.type = ElementType::Label;
    notice.id = std::string(kBufferingId);
    notice.text = "Buffering\xe2\x80\xa6";
    notice.focusable = false;
    notice.style.centered = true;
    notice.style.decoration = Decoration::Glass;
    notice.style.width = AxisSize{kBufferingWidth};
    notice.style.height = AxisSize{kBufferingHeight};
    notice.style.radius = kBufferingHeight / 2;
    notice.style.background = Rgb{16, 18, 26};
    notice.style.opacity = 225;
    notice.style.borderColor = Rgb{255, 255, 255};
    notice.style.borderAlpha = 32;
    notice.style.borderWidth = 1;
    notice.style.text = theme::weightedStyle(TextRole::Body, FontWeight::SemiBold, 24);
    bufferingNotice_.children.push_back(std::move(notice));
}

void PlayerHud::rebuild(FrameTime now) {
    const std::string previous = focus_.focusedId();
    build();
    // A control that disappeared (an unknown duration drops the timeline, an
    // empty chapter list drops its buttons) moves focus; animate that move.
    if (focus_.focusedId() != previous) animator_.retarget(focus_.focusedId(), now);
}

bool PlayerHud::structuralChange(const HudPlaybackState& state) const {
    if (state.title != state_.title || state.paused != state_.paused) return true;
    if (state.nextEpisodeLabel != state_.nextEpisodeLabel) return true;
    if (state.streamBadge != state_.streamBadge) return true;
    if (timelineWanted(state) != hasTimeline()) return true;
    if (state.chapterName != state_.chapterName) return true;
    // The next chapter line names a chapter or names none: which chapter it
    // names is structural, its countdown is not.
    const int next = nextChapterIndex(state);
    const int drawnNext = nextChapterIndex(state_);
    if (next != drawnNext) return true;
    if (hasChapters()) {
        const auto canAdvance = [&](const auto& s) {
            return s.positionNs && chapters_->nextIndex(*s.positionNs) >= 0;
        };
        if (canAdvance(state) != canAdvance(state_)) return true;
    }
    if (!state.chapterName.empty()) return false;
    // The fallback chapter label is the current chapter's timestamp, so a
    // boundary crossing changes a drawn label even when nothing else did.
    const int index = hasChapters() && state.positionNs ? chapters_->currentIndex(*state.positionNs)
                                                        : -1;
    return index != chapterIndex();
}

void PlayerHud::updateClockLabels() {
    if (!hasTimeline() || !state_.durationNs) return;
    if (Element* elapsed = findElement(root_, kElapsedId)) {
        if (!state_.positionNs) {
            // A seek is pending: no position is verified, so the clock shows
            // none rather than a stale one or 0:00.
            if (!elapsed->text.empty()) elapsed->text.clear();
            elapsedSecond_ = -1;
        } else if (*state_.positionNs / kSecondNs != elapsedSecond_) {
            elapsedSecond_ = *state_.positionNs / kSecondNs;
            elapsed->text = player::chapterTimestampLabel(*state_.positionNs);
        }
    }
    // The duration is fixed for one attempt, but a later observation can
    // correct it: the label follows without rebuilding the tree.
    if (Element* duration = findElement(root_, kDurationId)) {
        const std::string label = remainingLabel(state_);
        if (duration->text != label) duration->text = label;
    }
}

void PlayerHud::updateChapterLabels() {
    const int next = nextChapterIndex(state_);
    if (next < 0) return;
    const std::int64_t remaining = chapters_->entries()[next].startNs - *state_.positionNs;
    if (remaining / kSecondNs == drawnRemainingSecond_) return;
    drawnRemainingSecond_ = remaining / kSecondNs;
    if (Element* e = findElement(root_, kNextChapterId)) {
        e->text = nextChapterLabel();
        e->displayText = upNext(e->text);
    }
}

void PlayerHud::updateProgress() {
    if (!hasTimeline() || !state_.durationNs) return;
    // No verified position (a seek is pending): the bar keeps its place but
    // claims no progress.
    const int width = state_.positionNs ? progressWidth() : 0;
    if (width == progressPx_) return;
    progressPx_ = width;
    if (Element* fill = findElement(root_, kProgressId)) fill->style.width = AxisSize{width};
    // Geometry only: the tree and the focus graph are untouched, so this is a
    // re-solve of the same elements, not a rebuild.
    solveHudLayout();
}

void PlayerHud::setChapters(std::shared_ptr<const player::ChapterNavigation> chapters) {
    if (chapters == chapters_) return;
    const bool sameList = chapters && chapters_ && chapters->entries() == chapters_->entries();
    chapters_ = std::move(chapters);
    if (sameList) return; // a new owner for the same list moves nothing
    // The controls a chapter list carries appear or disappear: rebuild, and
    // land focus without an animation from a clock this call does not have.
    build();
    animator_.reset(focus_.focusedId());
    if (!hasChapters()) menu_.reset();
}

void PlayerHud::setTrackModel(TrackMenuModel model) {
    TrackMenuModel& stored = model.kind == TrackMenuModel::Kind::Audio ? audioTracks_
                                                                       : subtitleTracks_;
    if (stored == model) return; // the same rows again are not a change
    const bool hadAudio = hasAudioTracks();
    const bool hadSubtitles = hasSubtitleTracks();
    stored = std::move(model);
    // An open menu follows its rows without moving focus or its window.
    if (trackMenuOpen_ && trackMenu_.model().kind == stored.kind) trackMenu_.update(stored);
    if (hasAudioTracks() == hadAudio && hasSubtitleTracks() == hadSubtitles) return;
    // The controls a track list carries appear or disappear: rebuild, and land
    // focus where it was so the new controls do not steal it.
    build();
    animator_.reset(focus_.focusedId());
}

bool PlayerHud::openTrackMenu(TrackMenuModel::Kind kind) {
    const TrackMenuModel& model =
        kind == TrackMenuModel::Kind::Audio ? audioTracks_ : subtitleTracks_;
    if (model.rows.empty()) return false;
    // Focus never moves while the menu is open, so closing it lands the viewer
    // back on the control that opened it.
    trackMenu_.update(model);
    trackMenu_.open();
    trackMenuOpen_ = true;
    return true;
}

void PlayerHud::setSubtitleOptionsModel(const SubtitleOptionsModel& model) {
    if (!subtitleOptions_) subtitleOptions_.emplace();
    subtitleOptions_->setModel(model);
}

bool PlayerHud::openSubtitleOptions() {
    if (!subtitleOptions_) subtitleOptions_.emplace();
    subtitleOptions_->open();
    subtitleOptionsOpen_ = true;
    return true;
}

void PlayerHud::updatePlayback(const HudPlaybackState& state, FrameTime now) {
    frameTime_ = now;
    if (state.buffering || state_.buffering ||
        (timelineShown_ && (!state.positionNs || !state_.positionNs)))
        lastActivity_ = now;
    if (state.positionNs) pendingSkipTargetNs_.reset();
    if (structuralChange(state)) {
        const bool badgeChanged = state.streamBadge != state_.streamBadge;
        state_ = state;
        rebuild(now);
        if (badgeChanged) buildFormatBadge();
    } else {
        state_.positionNs = state.positionNs;
        state_.durationNs = state.durationNs;
        state_.buffering = state.buffering;
        updateClockLabels();
        updateChapterLabels();
        updateProgress();
    }
    if (bufferingNotice_.style.visible != state_.buffering) {
        bufferingNotice_.style.visible = state_.buffering;
        solveLayout(bufferingNotice_, LayoutConstraints{kCanvasWidth, kCanvasHeight});
    }
    if (menu_) {
        if (hasChapters())
            menu_->setCurrentIndex(chapterIndex());
        else
            menu_.reset(); // chapters vanished under an open overlay
    }
    if (scrubActive_) {
        if (!hasTimeline() || !state_.durationNs || *state_.durationNs <= 0) {
            clearScrub();
        } else if (scrubPreview_) {
            scrubPreview_ = std::clamp(*scrubPreview_, std::int64_t{0}, *state_.durationNs);
            updateScrubElements();
        }
    }
    // Paused playback, an armed scrub, an open sheet/track menu/options and an
    // open chapter list never auto-hide the action UI.
    if (visible_ && !state_.paused && !scrubActive_ && !menu_ && !trackMenuOpen_ &&
        !subtitleOptionsOpen_ && now - lastActivity_ >= kAutoHideDelay)
        visible_ = false;
}

void PlayerHud::update(PlayerHudModel model, FrameTime now) {
    setChapters(model.chapters
                    ? std::make_shared<const player::ChapterNavigation>(std::move(*model.chapters))
                    : nullptr);
    HudPlaybackState state;
    state.title = std::move(model.title);
    state.positionNs = model.positionNs;
    state.durationNs = model.durationNs;
    state.paused = model.paused;
    state.buffering = model.buffering;
    state.chapterName = std::move(model.chapterName);
    state.nextEpisodeLabel = std::move(model.nextEpisodeLabel);
    state.streamBadge = std::move(model.streamBadge);
    updatePlayback(state, now);
}

void PlayerHud::buildFormatBadge() {
    formatBadge_ = Element{};
    formatBadge_.id = "player-hud-format-root";
    formatBadge_.style.flow = Flow::Column;
    if (state_.streamBadge.empty()) return;
    const int badgeW = std::clamp(int(state_.streamBadge.size()) * 11 + 40, 180, 420);
    const int badgeH = 40;
    formatBadge_.style.padding = Insets{kCanvasWidth - kSafeX - badgeW, 52, kSafeX,
                                        kCanvasHeight - 52 - badgeH};
    Element pill = label("player-hud-format-badge", state_.streamBadge, 17, TextRole::Caption, false, 1, badgeH);
    pill.focusable = false;
    pill.style.centered = true;
    pill.style.decoration = Decoration::Glass;
    pill.style.width = AxisSize{badgeW};
    pill.style.height = AxisSize{badgeH};
    pill.style.radius = badgeH / 2;
    pill.style.background = Rgb{20, 22, 30};
    pill.style.opacity = 185;
    pill.style.borderColor = Rgb{255, 255, 255};
    pill.style.borderAlpha = 44;
    pill.style.borderWidth = 1;
    pill.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 17);
    pill.style.text.color = Rgb{242, 244, 248};
    formatBadge_.children.push_back(std::move(pill));
    solveLayout(formatBadge_, LayoutConstraints{kCanvasWidth, kCanvasHeight});
}

void PlayerHud::appendTo(FramePainter& painter, const PaintContext& context) const {
    if (visible_) {
        // Open Apple TV bottom cinema vignette scrim (zero box borders!).
        Element scrim;
        scrim.id = "player-hud-scrim";
        scrim.style.decoration = Decoration::Scrim;
        scrim.style.gradient = GradientDir::Vertical;
        scrim.style.background = Rgb{4, 5, 8};
        scrim.style.opacity = 0;
        scrim.style.background2 = Rgb{4, 5, 8};
        scrim.style.opacity2 = 235;
        scrim.rect = Rect{0, kScrimTopY, kCanvasWidth, kCanvasHeight - kScrimTopY};
        scrim.clip = scrim.rect;
        scrim.visible = true;
        painter.append(scrim, context);

        PaintContext chrome = context;
        const std::string chromeFocus = underlyingFocusedId();
        chrome.focusedId = hasTopLayer() ? std::string_view{} : std::string_view(chromeFocus);
        static const PoseSource neutralPose = [](std::string_view) { return FocusPose{}; };
        if (hasTopLayer()) chrome.pose = &neutralPose;
        painter.append(root_, chrome);
        if (trackMenuOpen_) {
            PaintContext menu = context;
            menu.focusedId = trackMenu_.focusedId();
            const PoseSource pose = [this](std::string_view id) {
                return trackMenu_.pose(id, frameTime_);
            };
            menu.pose = &pose;
            painter.append(trackMenu_.root(), menu);
        }
        if (subtitleOptionsOpen_ && subtitleOptions_) {
            PaintContext options = context;
            options.focusedId = subtitleOptions_->focusedId();
            const PoseSource optionsPose = [this](std::string_view id) {
                return subtitleOptions_->pose(id, frameTime_);
            };
            options.pose = &optionsPose;
            painter.append(subtitleOptions_->root(), options);
        }
    }
    // Transient 4-second top-right format badge (Dolby Vision / HDR10 / Atmos)
    // matching IMG_8725 00:40.
    if (hasOpenedAt_ && !formatBadge_.children.empty() &&
        frameTime_ - openedAt_ <= kFormatBadgeDuration) {
        painter.append(formatBadge_, context);
    }
    if (state_.buffering && bufferingNotice_.style.visible)
        painter.append(bufferingNotice_, context);
}

void PlayerHud::openChapterMenu() {
    if (!hasChapters()) return;
    menu_.emplace(*chapters_, chapterIndex());
}

PlayerHud::Result PlayerHud::activate() {
    const std::string& id = focus_.focusedId();
    if (id == kSkipBackId) return seekRelative(false);
    if (id == kSkipForwardId) return seekRelative(true);
    if (id == kPlayId) return {Result::Kind::TogglePause, 0};
    if (id == kPrevId)
        return state_.positionNs && chapters_->prevIndex(*state_.positionNs) >= 0
                   ? Result{Result::Kind::PrevChapter, 0} : Result{};
    if (id == kNextId && state_.positionNs) {
        const int next = chapters_->nextIndex(*state_.positionNs);
        if (next >= 0 && (!state_.durationNs || chapters_->jumpTarget(next) < *state_.durationNs))
            return {Result::Kind::NextChapter, 0};
        return {};
    }
    if (id == kChaptersId) {
        openChapterMenu();
        // Never report an overlay that did not open.
        return menu_ ? Result{Result::Kind::OpenChapterMenu, 0, -1} : Result{};
    }
    if (id == kAudioId || id == kSubtitlesId) {
        // Never report an overlay that did not open.
        return openTrackMenu(id == kAudioId ? TrackMenuModel::Kind::Audio
                                            : TrackMenuModel::Kind::Subtitle)
                   ? Result{Result::Kind::OpenTrackMenu, 0, -1}
                   : Result{};
    }
    if (id == kNextEpisodeId) {
        return !state_.nextEpisodeLabel.empty() ? Result{Result::Kind::NextEpisode, 0} : Result{};
    }
    // The timeline carries no playback action of its own: Enter arms the
    // explicit local scrub preview instead of hiding the chrome or seeking.
    if (id == kTrackId) {
        beginScrub();
        return {};
    }
    return {};
}

PlayerHud::Result PlayerHud::seekRelative(bool forward) const {
    // No verified position (a seek is pending) means nothing to step from: a
    // second Right must not seek from a guessed zero.
    if (!hasTimeline() || !state_.positionNs || !state_.durationNs) return {};
    const std::int64_t position = *state_.positionNs;
    const std::int64_t duration = *state_.durationNs;
    const std::int64_t raw = forward ? position + kSeekStepNs : position - kSeekStepNs;
    const std::int64_t target = std::clamp<std::int64_t>(raw, 0, duration);
    if (target == position) return {};
    return {Result::Kind::SeekRelative, target - position};
}

PlayerHud::Result PlayerHud::handleKey(RemoteKey key, FrameTime now) {
    lastActivity_ = now;
    frameTime_ = now;

    if (trackMenuOpen_) {
        // A track menu is a mode of the chrome: it owns every key until it
        // closes, and closing it never leaves the HUD.
        const TrackMenuResult choice = trackMenu_.handleKey(key, now);
        switch (choice.kind) {
            case TrackMenuResult::Kind::Back:
                trackMenuOpen_ = false;
                return {};
            case TrackMenuResult::Kind::Audio:
                trackMenuOpen_ = false;
                return {Result::Kind::AudioTrack, 0, choice.streamIndex};
            case TrackMenuResult::Kind::Subtitle:
                trackMenuOpen_ = false;
                return {Result::Kind::SubtitleTrack, 0, choice.streamIndex};
            case TrackMenuResult::Kind::SubtitlesOff:
                trackMenuOpen_ = false;
                return {Result::Kind::SubtitlesOff, 0, -1};
            case TrackMenuResult::Kind::SubtitleOptions:
                trackMenuOpen_ = false;
                openSubtitleOptions();
                return {Result::Kind::SubtitleSettings, 0, -1};
            case TrackMenuResult::Kind::None:
                return {};
        }
        return {};
    }

    if (subtitleOptionsOpen_ && subtitleOptions_) {
        const SubtitleOptionsResult result = subtitleOptions_->handleKey(key, now);
        switch (result.kind) {
            case SubtitleOptionsResult::Kind::Back:
                subtitleOptionsOpen_ = false;
                return {};
            case SubtitleOptionsResult::Kind::Changed:
            case SubtitleOptionsResult::Kind::Reset: {
                Result out;
                out.kind = Result::Kind::SubtitleControlsChanged;
                out.subtitleControls = result.controls;
                out.resetControls = result.kind == SubtitleOptionsResult::Kind::Reset;
                return out;
            }
            case SubtitleOptionsResult::Kind::None:
                return {};
        }
        return {};
    }

    if (menu_) {
        switch (menu_->handleKey(key, now)) {
            case ChapterMenu::Action::Selected: {
                const int index = menu_->focusedIndex();
                const std::int64_t start = chapters_ ? chapters_->jumpTarget(index) : -1;
                menu_.reset();
                if (start < 0) return {};
                return {Result::Kind::SeekTo, start};
            }
            case ChapterMenu::Action::Dismissed:
                menu_.reset();
                return {};
            case ChapterMenu::Action::None:
                return {};
        }
    }

    if (!visible_) {
        if (key == RemoteKey::Enter) {
            visible_ = true;
            focus_.restore(root_, graph_, std::string(kPlayId));
            animator_.retarget(focus_.focusedId(), now);
            return {Result::Kind::TogglePause, 0};
        }
        if (key == RemoteKey::Left || key == RemoteKey::Right) {
            visible_ = true;
            focus_.restore(root_, graph_,
                           hasTimeline() ? std::string(kTrackId) : std::string(kPlayId));
            animator_.retarget(focus_.focusedId(), now);
            const std::int64_t delta = key == RemoteKey::Left ? -kSeekStepNs : kSeekStepNs;
            if (state_.durationNs && *state_.durationNs > 0 && state_.positionNs) {
                pendingSkipTargetNs_ =
                    std::clamp(*state_.positionNs + delta, std::int64_t{0}, *state_.durationNs);
            }
            return {Result::Kind::SeekRelative, delta};
        }
        if (key == RemoteKey::Down || key == RemoteKey::Up) {
            visible_ = true;
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        return key == RemoteKey::Back ? Result{Result::Kind::Back, 0} : Result{};
    }

    const auto move = [&](Direction direction) {
        if (focus_.move(root_, graph_, direction)) animator_.retarget(focus_.focusedId(), now);
    };

    if (scrubActive_) {
        // Armed scrub preview owns the timeline keys: Left/Right move only the
        // local preview, OK commits exactly one seek, Back discards it and
        // returns to the HUD without any seek.
        switch (key) {
            case RemoteKey::Left:
                updateScrubPreview(false);
                return {};
            case RemoteKey::Right:
                updateScrubPreview(true);
                return {};
            case RemoteKey::Enter: {
                const std::optional<std::int64_t> target = scrubPreview_;
                const bool supported = target && hasTimeline() && state_.durationNs &&
                                       *state_.durationNs > 0;
                const std::optional<std::int64_t> observed = state_.positionNs;
                clearScrub();
                if (!supported) return {};
                if (observed && *observed == *target) return {};
                return {Result::Kind::SeekTo, *target};
            }
            case RemoteKey::Back:
                clearScrub();
                return {};
            case RemoteKey::Up:
                clearScrub();
                move(Direction::Up);
                return {};
            case RemoteKey::Down:
                clearScrub();
                move(Direction::Down);
                return {};
            case RemoteKey::LongPress:
                return {};
        }
        return {};
    }

    switch (key) {
        case RemoteKey::Up:
            move(Direction::Up);
            return {};
        case RemoteKey::Down:
            move(Direction::Down);
            return {};
        case RemoteKey::Left:
            if (focus_.focusedId() == kTrackId) {
                // Directional traversal never seeks: on the timeline it arms
                // the local preview and steps the preview only.
                if (beginScrub()) updateScrubPreview(false);
                return {};
            }
            move(Direction::Left);
            return {};
        case RemoteKey::Right:
            if (focus_.focusedId() == kTrackId) {
                if (beginScrub()) updateScrubPreview(true);
                return {};
            }
            move(Direction::Right);
            return {};
        case RemoteKey::Enter:
            return activate();
        case RemoteKey::Back:
            clearScrub();
            visible_ = false;
            return {};
        case RemoteKey::LongPress:
            return {};
    }
    return {};
}

} // namespace ui
