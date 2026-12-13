#include "ui/player_hud.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr int kCanvasWidth = 1920;
constexpr int kCanvasHeight = 1080;
constexpr int kSafeX = 120;
// The panel hugs the bottom of the frame: the top of the canvas keeps the
// video unobstructed.
constexpr int kPanelTop = 700;
constexpr int kPanelBottom = 60;
constexpr int kPanelPadding = 24;
constexpr int kPanelGap = 12;
constexpr int kTitleHeight = 40;
constexpr int kChapterHeight = 28;
constexpr int kTimelineHeight = 32;
constexpr int kTimelineGap = 16;
constexpr int kTimelineLabelWidth = 160;
// The labels are fixed, so the track keeps the exact remainder the solver
// would hand it; the progress fill needs that number before layout runs.
constexpr int kContentWidth = kCanvasWidth - 2 * kSafeX;
constexpr int kTrackWidth =
    kContentWidth - 2 * kPanelPadding - 2 * (kTimelineLabelWidth + kTimelineGap);
constexpr int kTransportHeight = 56;
constexpr int kButtonWidth = 150;
constexpr int kChaptersButtonWidth = 170;
constexpr Rgb kPanelColor{18, 18, 22};
constexpr Rgb kTrackColor{44, 44, 50};
constexpr Rgb kProgressColor{0x5A, 0x9F, 0xD4};

constexpr std::string_view kRootId = "player-hud-root";
constexpr std::string_view kPanelId = "player-hud-panel";
constexpr std::string_view kTrackId = "player-hud-track";
constexpr std::string_view kPlayId = "player-hud-play";
constexpr std::string_view kPrevId = "player-hud-chapter-prev";
constexpr std::string_view kNextId = "player-hud-chapter-next";
constexpr std::string_view kChaptersId = "player-hud-chapters";

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

Element button(std::string_view id, std::string text, int width, int height) {
    Element e;
    e.type = ElementType::Button;
    e.id = id;
    e.text = std::move(text);
    e.focusable = true;
    e.style.width = AxisSize{width};
    e.style.height = AxisSize{height};
    return e;
}

} // namespace

PlayerHud::PlayerHud(PlayerHudModel model, FrameTime now)
    : model_(std::move(model)), lastActivity_(now) {
    build();
    // The initial focus is lifted like any other, so exactly one control reads
    // as focused from the first painted frame.
    animator_.retarget(focus_.focusedId(), now);
}

bool PlayerHud::hasTimeline() const {
    if (!model_.positionNs || !model_.durationNs) return false;
    // A position outside the duration is an inconsistent snapshot: drawing it
    // would claim bounds nobody observed.
    return *model_.durationNs > 0 && *model_.positionNs >= 0 &&
           *model_.positionNs <= *model_.durationNs;
}

bool PlayerHud::hasChapters() const {
    return model_.chapters && !model_.chapters->empty();
}

int PlayerHud::chapterIndex() const {
    if (!hasChapters() || !model_.positionNs) return -1;
    return model_.chapters->currentIndex(*model_.positionNs);
}

std::string PlayerHud::chapterLabel() const {
    if (!model_.chapterName.empty()) return model_.chapterName;
    const int index = chapterIndex();
    if (index < 0) return {};
    return player::chapterTimestampLabel(model_.chapters->entries()[index].startNs);
}

int PlayerHud::progressWidth() const {
    const double fraction = double(*model_.positionNs) / double(*model_.durationNs);
    return int(std::lround(std::clamp(fraction, 0.0, 1.0) * kTrackWidth));
}

void PlayerHud::build() {
    const bool timeline = hasTimeline();
    const bool chapters = hasChapters();
    const std::string chapter = chapters ? chapterLabel() : std::string();

    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kPanelTop, kSafeX, kPanelBottom};

    Element panel;
    panel.id = std::string(kPanelId);
    panel.style.flow = Flow::Column;
    panel.style.gap = kPanelGap;
    panel.style.padding = Insets{kPanelPadding, kPanelPadding, kPanelPadding, kPanelPadding};
    panel.style.background = kPanelColor;
    panel.children.push_back(label("player-hud-title", model_.title, kTitleHeight));
    if (!chapter.empty())
        panel.children.push_back(label("player-hud-chapter", chapter, kChapterHeight));

    // Controls in Up/Down order; the timeline sits above the transport row.
    std::vector<std::string> transport;
    if (chapters) transport.push_back(std::string(kPrevId));
    transport.push_back(std::string(kPlayId));
    if (chapters) transport.push_back(std::string(kNextId));
    if (chapters) transport.push_back(std::string(kChaptersId));

    if (timeline) {
        Element row;
        row.id = "player-hud-timeline";
        row.style.flow = Flow::Row;
        row.style.gap = kTimelineGap;
        row.style.height = AxisSize{kTimelineHeight};
        row.children.push_back(
            label("player-hud-elapsed", player::chapterTimestampLabel(*model_.positionNs),
                  kTimelineHeight));

        Element track = button(kTrackId, {}, kTrackWidth, kTimelineHeight);
        track.style.background = kTrackColor;
        Element fill;
        fill.id = "player-hud-progress";
        fill.style.width = AxisSize{progressWidth()};
        fill.style.height = AxisSize{kTimelineHeight};
        fill.style.background = kProgressColor;
        track.children.push_back(std::move(fill));
        row.children.push_back(std::move(track));

        row.children.push_back(label("player-hud-duration",
                                     player::chapterTimestampLabel(*model_.durationNs),
                                     kTimelineHeight));
        panel.children.push_back(std::move(row));
    }

    Element bar;
    bar.id = "player-hud-transport";
    bar.style.flow = Flow::Row;
    bar.style.gap = kTimelineGap;
    bar.style.height = AxisSize{kTransportHeight};
    for (const std::string& id : transport) {
        if (id == kPlayId) {
            bar.children.push_back(button(kPlayId, model_.paused ? "Play" : "Pause", kButtonWidth,
                                          kTransportHeight));
        } else if (id == kPrevId) {
            bar.children.push_back(button(kPrevId, "< Prev", kButtonWidth, kTransportHeight));
        } else if (id == kNextId) {
            bar.children.push_back(button(kNextId, "Next >", kButtonWidth, kTransportHeight));
        } else {
            bar.children.push_back(
                button(kChaptersId, "Chapters", kChaptersButtonWidth, kTransportHeight));
        }
    }
    panel.children.push_back(std::move(bar));
    root_.children.push_back(std::move(panel));

    // The panel is solved first: focus resolves against the laid-out tree.
    solveLayout(root_, LayoutConstraints{kCanvasWidth, kCanvasHeight});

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

void PlayerHud::openChapterMenu() {
    if (!hasChapters()) return;
    menu_.emplace(*model_.chapters, chapterIndex());
}

PlayerHud::Result PlayerHud::activate() {
    const std::string& id = focus_.focusedId();
    if (id == kPlayId) return {Result::Kind::TogglePause, 0};
    if (id == kPrevId) return chapterIndex() > 0 ? Result{Result::Kind::PrevChapter, 0} : Result{};
    if (id == kNextId)
        return chapterIndex() + 1 < model_.chapters->count()
                   ? Result{Result::Kind::NextChapter, 0}
                   : Result{};
    if (id == kChaptersId) {
        openChapterMenu();
        // Never report an overlay that did not open.
        return menu_ ? Result{Result::Kind::OpenChapterMenu, 0} : Result{};
    }
    // The timeline carries no action of its own: Enter there dismisses the
    // chrome, which is the only way Enter hides a revealed HUD.
    visible_ = false;
    return {};
}

PlayerHud::Result PlayerHud::seekRelative(bool forward) const {
    if (!hasTimeline()) return {};
    const std::int64_t position = *model_.positionNs;
    const std::int64_t duration = *model_.durationNs;
    const std::int64_t raw = forward ? position + kSeekStepNs : position - kSeekStepNs;
    const std::int64_t target = std::clamp<std::int64_t>(raw, 0, duration);
    if (target == position) return {};
    return {Result::Kind::SeekRelative, target - position};
}

void PlayerHud::update(PlayerHudModel model, FrameTime now) {
    model_ = std::move(model);
    if (menu_) {
        if (hasChapters())
            menu_->setCurrentIndex(chapterIndex());
        else
            menu_.reset(); // chapters vanished under an open overlay
    }
    const std::string previous = focus_.focusedId();
    build();
    // A control that disappeared (an unknown duration drops the timeline, an
    // empty chapter list drops its buttons) moves focus; animate that move.
    if (focus_.focusedId() != previous) animator_.retarget(focus_.focusedId(), now);
    // An open overlay counts as activity the viewer is looking at.
    if (visible_ && !menu_ && now - lastActivity_ >= kAutoHideDelay) visible_ = false;
}

PlayerHud::Result PlayerHud::handleKey(RemoteKey key, FrameTime now) {
    lastActivity_ = now;

    if (menu_) {
        switch (menu_->handleKey(key, now)) {
            case ChapterMenu::Action::Selected: {
                const int index = menu_->focusedIndex();
                const std::int64_t start =
                    model_.chapters ? model_.chapters->jumpTarget(index) : -1;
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
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        return key == RemoteKey::Back ? Result{Result::Kind::Back, 0} : Result{};
    }

    const auto move = [&](Direction direction) {
        if (focus_.move(root_, graph_, direction)) animator_.retarget(focus_.focusedId(), now);
    };
    switch (key) {
        case RemoteKey::Up:
            move(Direction::Up);
            return {};
        case RemoteKey::Down:
            move(Direction::Down);
            return {};
        case RemoteKey::Left:
            if (focus_.focusedId() == kTrackId)
                return seekRelative(false);
            move(Direction::Left);
            return {};
        case RemoteKey::Right:
            if (focus_.focusedId() == kTrackId)
                return seekRelative(true);
            move(Direction::Right);
            return {};
        case RemoteKey::Enter:
            return activate();
        case RemoteKey::Back:
            visible_ = false;
            return {};
        case RemoteKey::LongPress:
            return {};
    }
    return {};
}

} // namespace ui
