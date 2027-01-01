#include "ui/sources_screen.hpp"

#include <algorithm>
#include <string_view>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 72;
constexpr int kRowGap = 8;
// The add row sits above the scrolling window, so the list is one row taller
// than the number of visible source rows. The recovery action row takes the
// last source row's slot, so the list keeps the same height either way.
constexpr int kListHeight = kRowHeight + kRowGap +
    SourcesScreen::kVisibleRows * kRowHeight + (SourcesScreen::kVisibleRows - 1) * kRowGap;
constexpr std::string_view kRowPrefix = "source-";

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

std::string rowId(int index) { return std::string(kRowPrefix) + std::to_string(index); }

std::string sourceKey(const media::MediaSource& source) {
    return source.sourceId.empty() ? media::sourceIdFor(source.uri) : source.sourceId;
}

int sourceIndexFor(const std::vector<media::MediaSource>& sources, std::string_view sourceId) {
    if (sourceId.empty()) return -1;
    for (int i = 0; i < (int)sources.size(); ++i)
        if (sourceKey(sources[i]) == sourceId) return i;
    return -1;
}

std::string sourceLabel(const media::MediaSource& source) {
    const auto params = source.uri.find_first_of("?#");
    const auto base = source.uri.substr(0, params);
    std::string out = media::redactUri(base);
    if (params != std::string::npos) {
        const auto title = media::displayTitle(source.uri);
        if (!title.empty() && title != media::displayTitle(base) &&
            title.find("://") == std::string::npos)
            out = title + " · " + out;
        out += " (parameters redacted)";
    }
    if (!source.available) out += " - unavailable";
    return out;
}

// Row to land on: the selection, clamped into a non-empty list; -1 for the
// empty list (focus then reaches the add row).
int initialRow(const std::vector<media::MediaSource>& sources, int preferred) {
    if (sources.empty()) return -1;
    return std::clamp(preferred, 0, (int)sources.size() - 1);
}

// Window start that keeps `index` inside `rows` visible rows, clamped to the
// list.
int windowFor(int start, int index, int count, int rows) {
    if (index < 0) return 0;
    if (index < start) start = index;
    if (index >= start + rows) start = index - rows + 1;
    return std::clamp(start, 0, std::max(0, count - rows));
}

Element actionButton(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.centered = true;
    e.style.decoration = Decoration::Action;
    e.style.radius = kRowHeight / 2;
    e.style.background = Rgb{30, 34, 46};
    e.style.width = AxisSize{220};
    e.style.height = AxisSize{kRowHeight};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
    return e;
}

} // namespace

SourcesScreen::SourcesScreen(media::SourcesModel& model, FrameTime now, bool reserveTopBar)
    : model_(model), reserveTopBar_(reserveTopBar) {
    (void)now;
    build(initialRow(model_.sources(), model_.selectedIndex()));
    animator_.reset(focus_.focusedId());
}

void SourcesScreen::build(int focusRow) {
    const auto& sources = model_.sources();
    const int count = (int)sources.size();
    if (!recoverySourceId_.empty() && recoveryIndex() < 0) recoverySourceId_.clear();
    const int recoveryRow = recoveryIndex();
    const bool recovery = !recoverySourceId_.empty() && recoveryRow >= 0 && recoveryRow < count;
    const int rows = recovery ? kVisibleRows - 1 : kVisibleRows;
    windowStart_ = windowFor(windowStart_, recovery ? recoveryRow : focusRow, count, rows);

    root_ = Element{};
    root_.id = "sources-root";
    root_.style.decoration = Decoration::Hero;
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, reserveTopBar_ ? 0 : 88, 88, 0};
    root_.style.gap = 24;
    if (reserveTopBar_) {
        Element slot;
        slot.id = "topbar-slot";
        slot.style.flow = Flow::Row;
        slot.style.height = AxisSize{theme::kHomeTopBarSlotHeight};
        slot.style.padding = Insets{0, theme::kTopBarInsetTop, 0, 0};
        slot.style.gap = 0;
        root_.children.push_back(std::move(slot));
    }
    Element sTitle = label("sources-title", "Sources", 48, TextRole::Title, false, 1, 48);
    sTitle.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 48);
    root_.children.push_back(std::move(sTitle));

    Element list;
    list.id = "sources-list";
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.width = AxisSize{1120};
    list.style.background = Rgb{28, 29, 33};
    list.style.decoration = Decoration::Glass;
    list.style.radius = 36;
    list.style.opacity = 180;
    list.style.padding = Insets{12, 10, 12, 10};
    list.style.height = AxisSize{kListHeight + 20}; // rows scroll under a fixed window

    graph_ = FocusGraph{};
    {
        Element add;
        add.type = ElementType::Button;
        add.id = std::string(kAddRowId);
        add.text = "Add source";
        add.focusable = true;
        add.style.radius = 16;
        add.style.icon = IconKind::Plus;
        add.style.iconSize = 22;
        add.style.background = Rgb{30, 36, 50};
        add.style.opacity = 0;
        add.style.height = AxisSize{kRowHeight};
        add.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 24);
        list.children.push_back(std::move(add));
        graph_.landingOrder.push_back(std::string(kAddRowId));
    }
    const int end = std::min(count, windowStart_ + rows);
    for (int i = windowStart_; i < end; ++i) {
        const std::string id = rowId(i);
        Element row;
        row.type = ElementType::Button;
        row.id = id;
        row.text = sourceLabel(sources[i]);
        const auto& source = sources[i];
        const auto title = media::displayTitle(source.uri);
        if (!title.empty() && title.find_first_of("?#") == std::string::npos &&
            title.find("://") == std::string::npos) {
            row.displayText = title;
            if (!source.available) row.displayText += "  ·  Unavailable";
        }
        row.focusable = true;
        row.style.radius = 16;
        row.style.icon = IconKind::Film;
        row.style.iconSize = 20;
        row.style.background = sources[i].available ? Rgb{24, 27, 36} : theme::kRefusedRow;
        row.style.opacity = sources[i].available ? 0 : 140;
        row.style.height = AxisSize{kRowHeight};
        row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 22);
        list.children.push_back(std::move(row));
        graph_.landingOrder.push_back(id);
    }
    if (sources.empty()) {
        Element empty;
        empty.type = ElementType::Label;
        empty.id = "sources-empty";
        empty.text = "No sources. Add a file or URL.";
        empty.style.height = AxisSize{48};
        empty.style.text = theme::roleStyle(TextRole::Body, 32);
        list.children.push_back(std::move(empty));
    }
    if (recovery) {
        Element actions;
        actions.id = "sources-recovery";
        actions.style.flow = Flow::Row;
        actions.style.gap = 24;
        actions.style.height = AxisSize{kRowHeight};
        actions.children.push_back(actionButton(std::string(kRetryId), "Retry"));
        actions.children.push_back(actionButton(std::string(kRemoveId), "Remove"));
        list.children.push_back(std::move(actions));
        graph_.landingOrder.push_back(std::string(kRetryId));
        graph_.landingOrder.push_back(std::string(kRemoveId));
    }
    root_.children.push_back(std::move(list));
    Element statusLabel =
        label("sources-status",
              status_.empty() && !sources.empty()
                  ? "Hold OK on any source to remove"
                  : status_,
              22, TextRole::Caption, false, 1, 32);
    if (status_.find("avformat_open_input") != std::string::npos ||
        status_.find("range-avio") != std::string::npos) {
        statusLabel.displayText = "Could not open source — check that the file or server is reachable";
    }
    statusLabel.style.text.color = theme::textMuted();
    root_.children.push_back(std::move(statusLabel));
    solveLayout(root_, LayoutConstraints{1920, 1080});

    if (recovery) {
        // The action set owns the only focus; the row it acts on keeps its
        // unavailable marking but not the focus pose.
        focus_.restore(root_, graph_,
                       focus_.focusedId() == std::string(kRemoveId) ? kRemoveId : kRetryId);
        model_.select(recoveryRow);
    } else if (focusRow >= 0 && focusRow < count) {
        focus_.restore(root_, graph_, rowId(focusRow));
        const int focused = focusedIndex();
        if (focused >= 0) model_.select(focused); // selection mirrors focus
    } else {
        focus_.reconcile(root_, graph_);
    }
    const int landed = focusedIndex();
    if (recovery) {
        focusedSourceId_ = recoverySourceId_;
    } else if (landed >= 0 && landed < count) {
        focusedSourceId_ = sourceKey(sources[landed]);
    } else {
        focusedSourceId_.clear();
    }
}

void SourcesScreen::setStatus(const std::string& text) {
    status_ = text;
    if (Element* e = findElement(root_, "sources-status")) e->text = status_;
}

int SourcesScreen::focusedIndex() const {
    const std::string& id = focus_.focusedId();
    if (id.rfind(kRowPrefix, 0) != 0) return -1;
    try {
        return std::stoi(id.substr(kRowPrefix.size()));
    } catch (const std::exception&) {
        return -1;
    }
}

int SourcesScreen::recoveryIndex() const {
    if (recoverySourceId_.empty()) return -1;
    return sourceIndexFor(model_.sources(), recoverySourceId_);
}

void SourcesScreen::refresh(FrameTime now) {
    (void)now;
    const auto& sources = model_.sources();
    if (!recoverySourceId_.empty() && recoveryIndex() < 0)
        recoverySourceId_.clear(); // armed target disappeared: never retarget
    // Keep focus on the same stable source when an earlier row moves it.
    int keep = focusedIndex() >= 0 ? focusedIndex() : model_.selectedIndex();
    if (!focusedSourceId_.empty()) {
        const int found = sourceIndexFor(sources, focusedSourceId_);
        if (found >= 0) keep = found;
    }
    if (!recoverySourceId_.empty() && recoveryIndex() >= 0) keep = recoveryIndex();
    build(initialRow(sources, keep));
    animator_.reset(focus_.focusedId());
}

void SourcesScreen::focusRow(int index, FrameTime now) {
    (void)now;
    build(initialRow(model_.sources(), index));
    animator_.reset(focus_.focusedId());
}

void SourcesScreen::closeRecovery(FrameTime now) {
    (void)now;
    if (recoverySourceId_.empty()) return;
    const int row = recoveryIndex();
    recoverySourceId_.clear();
    build(initialRow(model_.sources(), row >= 0 ? row : model_.selectedIndex()));
    animator_.reset(focus_.focusedId());
}

SourcesScreen::Action SourcesScreen::handleKey(RemoteKey key, FrameTime now) {
    if (!recoverySourceId_.empty()) {
        if (recoveryIndex() < 0) {
            recoverySourceId_.clear();
            build(initialRow(model_.sources(), model_.selectedIndex()));
            animator_.reset(focus_.focusedId());
        } else {
            return handleRecoveryKey(key, now);
        }
    }
    const auto& sources = model_.sources();
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            if (focus_.focusedId() == kAddRowId) {
                // Down leaves the add row for the first source.
                if (key == RemoteKey::Down && !sources.empty()) {
                    build(0);
                    animator_.retarget(focus_.focusedId(), now);
                }
                return Action::None; // Up clamps on the add row
            }
            const int from = focusedIndex();
            const int next = from + (key == RemoteKey::Up ? -1 : 1);
            if (next < 0) { // Up from the first source: add row
                build(from);
                focus_.restore(root_, graph_, std::string(kAddRowId));
                animator_.retarget(focus_.focusedId(), now);
                return Action::None;
            }
            if (next >= (int)sources.size()) return Action::None; // clamp at the end
            build(next);
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        case RemoteKey::Enter: {
            if (focus_.focusedId() == kAddRowId) return Action::AddSource;
            const int index = focusedIndex();
            if (index < 0 || index >= (int)sources.size()) return Action::None;
            if (!sources[index].available) {
                // Unavailable: arm recovery on this stable source id, never a
                // row index that an earlier removal could shift.
                recoverySourceId_ = sourceKey(sources[index]);
                build(index);
                animator_.retarget(focus_.focusedId(), now);
                return Action::None;
            }
            model_.select(index);
            return Action::OpenSelected;
        }
        case RemoteKey::LongPress: {
            if (focus_.focusedId() == kAddRowId) return Action::None;
            const int index = focusedIndex();
            if (index < 0 || index >= (int)sources.size()) return Action::None;
            recoverySourceId_ = sourceKey(sources[index]);
            build(index);
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        case RemoteKey::Back:
            return Action::Back;
        default:
            return Action::None;
    }
}

SourcesScreen::Action SourcesScreen::handleRecoveryKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            const std::string next = focus_.focusedId() == std::string(kRetryId)
                                          ? std::string(kRemoveId)
                                          : std::string(kRetryId);
            focus_.restore(root_, graph_, next);
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        case RemoteKey::Enter:
            return focus_.focusedId() == std::string(kRemoveId) ? Action::Remove : Action::Retry;
        case RemoteKey::Back: {
            const int row = recoveryIndex();
            recoverySourceId_.clear();
            build(initialRow(model_.sources(), row));
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        default:
            return Action::None;
    }
}

} // namespace ui
