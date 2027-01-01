#include "ui/track_menu.hpp"

#include <algorithm>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 56;
constexpr int kRowGap = 6;
constexpr int kPopoverPad = 24;
constexpr int kPopoverBottom = 218;
constexpr int kPopoverRight = 88;
constexpr int kAudioPopoverWidth = 580;
constexpr int kSubtitlePopoverWidth = 480;
constexpr int kTitleBoxHeight = 34;
// Rows scroll under a fixed-height window, so a long list never grows the
// popover past the lower-right anchor.
constexpr int kListHeight =
    TrackMenu::kVisibleRows * kRowHeight + (TrackMenu::kVisibleRows - 1) * kRowGap;
constexpr int kPanelHeight =
    2 * kPopoverPad + kTitleBoxHeight + 14 + kListHeight;
constexpr std::string_view kRowPrefix = "track-row-";
constexpr std::string_view kRootId = "track-menu-root";
constexpr std::string_view kPanelId = "track-menu-panel";
constexpr std::string_view kTitleId = "track-menu-title";
constexpr std::string_view kListId = "track-menu-list";
constexpr std::string_view kCommentaryLabel = "Commentary";
constexpr std::string_view kForcedLabel = "Forced";
constexpr std::string_view kHzLabel = "Hearing impaired";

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

// Joins the parts a probe reported, skipping the ones it did not, so a missing
// fact never leaves a dangling separator.
void appendPart(std::string& text, std::string_view part) {
    if (part.empty()) return;
    if (!text.empty()) text += " - ";
    text += part;
}

// One row as the viewer reads it: what the file carries, then the marks that
// make its state visible.
std::string rowText(const TrackRow& row, bool active, bool pending) {
    std::string text;
    if (active) text += TrackMenu::kActiveMarker;
    std::string facts;
    appendPart(facts, row.title);
    if (row.commentary) appendPart(facts, kCommentaryLabel);
    if (row.forced) appendPart(facts, kForcedLabel);
    if (row.hearingImpaired) appendPart(facts, kHzLabel);
    appendPart(facts, row.detail);
    if (!row.supported)
        appendPart(facts, row.refusalReason.empty() ? TrackMenu::kUnavailableLabel
                                                    : std::string_view(row.refusalReason));
    text += facts;
    if (pending) text += TrackMenu::kPendingMarker;
    return text;
}

// Translate complete probe tokens only. Preserve custom names and all
// availability, commentary, accessibility and selection marks.
std::string trackLabel(std::string text) {
    static constexpr std::pair<std::string_view, std::string_view> names[] = {
        {"eng","English"}, {"hin","Hindi"}, {"tam","Tamil"}, {"tel","Telugu"},
        {"mal","Malayalam"}, {"kan","Kannada"}, {"ben","Bengali"}, {"mar","Marathi"},
        {"spa","Spanish"}, {"fra","French"}, {"fre","French"}, {"ger","German"},
        {"deu","German"}, {"ita","Italian"}, {"por","Portuguese"}, {"jpn","Japanese"},
        {"chi","Chinese"}, {"zho","Chinese"}, {"kor","Korean"}, {"ara","Arabic"},
        {"rus","Russian"}, {"dut","Dutch"}, {"und","Unspecified"},
        {"hdmv_pgs_subtitle","PGS"}, {"dvd_subtitle","VobSub"}, {"subrip","SRT"},
        {"ass","ASS"}, {"webvtt","WebVTT"}, {"commentary","Commentary"}
    };
    for (std::size_t i = 0; i < text.size();) {
        auto end = text.find(' ', i);
        if (end == std::string::npos) end = text.size();
        const auto part = std::string_view(text).substr(i, end - i);
        for (const auto& [code, label] : names) {
            if (part != code) continue;
            text.replace(i, end - i, label);
            end = i + label.size();
            break;
        }
        i = end + 1;
    }
    // Hide the probe's sampling/bitrate suffix on lossless surround tracks.
    if (text.find("DTS-HD Master Audio / ") != std::string::npos) {
        const auto hz = text.find(" kHz / ");
        const auto end = text.rfind(" · ");
        if (hz != std::string::npos && end != std::string::npos && hz < end) {
            const auto start = text.rfind(" / ", hz);
            if (start != std::string::npos) text.erase(start, end-start);
        }
    }
    for (auto i = text.find(" - "); i != std::string::npos; i = text.find(" - ", i+4))
        text.replace(i, 3, " · ");
    return text;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

} // namespace

std::string audioTrackDetail(std::string_view codec, std::string_view layout, int channels) {
    std::string detail(codec);
    const auto add = [&detail](std::string_view part) {
        if (part.empty()) return;
        if (!detail.empty()) detail += ' ';
        detail += part;
    };
    if (!layout.empty()) {
        add(layout);
    } else if (channels == 1) {
        add("1 channel");
    } else if (channels > 1) {
        add(std::to_string(channels) + " channels");
    }
    return detail;
}

int TrackMenu::focusedRow() const {
    const std::string& id = focus_.focusedId();
    if (id.size() <= kRowPrefix.size() || id.compare(0, kRowPrefix.size(), kRowPrefix) != 0)
        return -1;
    int row = 0;
    for (char c : std::string_view(id).substr(kRowPrefix.size())) {
        if (!isDigit(c)) return -1;
        row = row * 10 + (c - '0');
    }
    return row < static_cast<int>(entries_.size()) ? row : -1;
}

int TrackMenu::activeRow() const {
    const bool subtitles = model_.kind == TrackMenuModel::Kind::Subtitle;
    // Off is the first row of the subtitle menu and the active one while the
    // session reports no subtitle stream.
    if (model_.activeIndex < 0) return subtitles ? 0 : -1;
    if (model_.activeIndex >= static_cast<int>(model_.rows.size())) return -1;
    return model_.activeIndex + (subtitles ? 1 : 0);
}

int TrackMenu::firstChoosableRow() const {
    for (int i = 0; i < static_cast<int>(entries_.size()); ++i)
        if (entries_[i].choosable) return i;
    return -1;
}

int TrackMenu::nextChoosableRow(int from, int step) const {
    for (int i = from + step; i >= 0 && i < static_cast<int>(entries_.size()); i += step)
        if (entries_[i].choosable) return i;
    return -1;
}

void TrackMenu::apply() {
    entries_.clear();
    rowIds_.clear();
    const bool subtitles = model_.kind == TrackMenuModel::Kind::Subtitle;
    const int count = static_cast<int>(model_.rows.size());
    entries_.reserve(static_cast<std::size_t>(count) + (subtitles ? 1 : 0));

    if (subtitles) {
        Entry off;
        off.text = model_.activeIndex < 0 ? std::string(kActiveMarker) : std::string();
        off.text += kOffLabel;
        off.choosable = true;
        off.choice = TrackMenuResult{TrackMenuResult::Kind::SubtitlesOff, -1};
        entries_.push_back(std::move(off));
    }
    for (int i = 0; i < count; ++i) {
        const TrackRow& row = model_.rows[i];
        Entry entry;
        entry.text = rowText(row, i == model_.activeIndex, i == model_.pendingIndex);
        // A refused stream is listed with its reason but cannot be chosen.
        entry.choosable = row.supported;
        entry.choice = TrackMenuResult{
            subtitles ? TrackMenuResult::Kind::Subtitle : TrackMenuResult::Kind::Audio,
            row.streamIndex};
        entries_.push_back(std::move(entry));
    }
    if (subtitles) {
        // The options row follows every track: a viewer can reach Delay, Size,
        // Offset, Background and Reset from the Subtitles pane without adding a
        // dead row to audio or claiming to open a sheet that did not exist.
        Entry options;
        options.text = "Subtitles options";
        options.choosable = true;
        options.choice = TrackMenuResult{TrackMenuResult::Kind::SubtitleOptions, -1};
        entries_.push_back(std::move(options));
    }
    rowIds_.reserve(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i)
        rowIds_.push_back(std::string(kRowPrefix) + std::to_string(i));
}

void TrackMenu::update(const TrackMenuModel& model) {
    if (model == model_) return; // not a change: focus and the window stay put
    // The viewer's row, held across the rebuild: a selection update never
    // steals focus.
    const int keep = focusedRow();
    model_ = model;
    apply();
    dirty_ = true;
    showRow(keep);
}

void TrackMenu::open() {
    const int active = activeRow();
    const int row = active >= 0 ? active : firstChoosableRow();
    showRow(row);
    // Open without an easing from an earlier visit: the landed row reads as
    // focused from the first painted frame.
    animator_.reset(focusedId());
}

void TrackMenu::showRow(int row) {
    const int count = static_cast<int>(entries_.size());
    const int rows = std::min(count, kVisibleRows);
    if (row >= 0) {
        if (row < windowStart_) windowStart_ = row;
        if (row >= windowStart_ + rows) windowStart_ = row - rows + 1;
    }
    windowStart_ = std::clamp(windowStart_, 0, std::max(0, count - rows));
    if (dirty_ || windowStart_ != builtStart_) {
        build(row);
        dirty_ = false;
        return;
    }
    // The same window and the same rows are already in the tree: only the focus
    // moves, so no element is recreated.
    if (row >= 0 && row < count)
        focus_.restore(root_, graph_, rowIds_[row]);
    else
        focus_.reconcile(root_, graph_);
}

FocusPose TrackMenu::pose(std::string_view id, FrameTime now) const {
    FocusPose p = animator_.pose(id, now);
    // Use a small lift-free focus adjustment with minimal
    // scale and zero vertical collision with neighbors.
    p.scale = 1.0f + (p.scale - 1.0f) * 0.22f;
    p.liftPx = 0.0f;
    p.shadowOffsetPx *= 0.35f;
    return p;
}

void TrackMenu::build(int focusRow) {
    const int count = static_cast<int>(entries_.size());
    const int rows = std::min(count, kVisibleRows);
    const bool isAudio = model_.kind == TrackMenuModel::Kind::Audio;
    const int popoverW = isAudio ? kAudioPopoverWidth : kSubtitlePopoverWidth;
    const int contentListH = rows * kRowHeight + std::max(0, rows - 1) * kRowGap;
    const int panelH = 2 * kPopoverPad + kTitleBoxHeight + 14 + contentListH;
    const int padTop = std::max(40, theme::kCanvasHeight - kPopoverBottom - panelH);
    const int padLeft = std::max(40, theme::kCanvasWidth - kPopoverRight - popoverW);
    builtStart_ = windowStart_;

    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{padLeft, padTop, kPopoverRight, kPopoverBottom};

    Element panel;
    panel.id = std::string(kPanelId);
    panel.style.flow = Flow::Column;
    panel.style.gap = 14;
    panel.style.padding = Insets{kPopoverPad, kPopoverPad, kPopoverPad, kPopoverPad};
    panel.style.height = AxisSize{panelH};
    panel.style.decoration = Decoration::Glass;
    panel.style.background = Rgb{30, 32, 40};
    panel.style.opacity = 216;
    panel.style.radius = 36;
    panel.style.borderColor = Rgb{255, 255, 255};
    panel.style.borderAlpha = 48;
    panel.style.borderWidth = 1;
    Element heading = label(std::string(kTitleId), isAudio ? "Audio" : "Subtitles",
                            24, TextRole::Heading, false, 1, kTitleBoxHeight);
    heading.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 24);
    heading.style.text.color = Rgb{248, 250, 255};
    panel.children.push_back(std::move(heading));

    Element list;
    list.id = std::string(kListId);
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.height = AxisSize{contentListH};
    list.style.clipChildren = true;

    graph_ = FocusGraph{};
    const int end = std::min(count, windowStart_ + rows);
    for (int i = windowStart_; i < end; ++i) {
        const Entry& entry = entries_[i];
        Element row;
        row.type = entry.choosable ? ElementType::Button : ElementType::Container;
        row.id = rowIds_[i];
        row.text = entry.text;
        row.displayText = trackLabel(row.text);
        row.focusable = entry.choosable;
        row.enabled = entry.choosable;
        row.style.height = AxisSize{kRowHeight};
        row.style.radius = kRowHeight / 2;
        row.style.background = Rgb{255, 255, 255};
        row.style.opacity = 0;
        row.style.borderAlpha = 0;
        row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
        if (!entry.choosable) {
            row.style.background = theme::kRefusedRow;
            row.style.opacity = 200;
            row.style.text.color = Rgb{238, 198, 204};
        }
        list.children.push_back(std::move(row));
        if (entry.choosable) graph_.landingOrder.push_back(rowIds_[i]);
    }
    panel.children.push_back(std::move(list));
    root_.children.push_back(std::move(panel));
    solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});

    if (focusRow >= 0 && focusRow < count)
        focus_.restore(root_, graph_, rowIds_[focusRow]);
    else
        focus_.reconcile(root_, graph_);
}

TrackMenuResult TrackMenu::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            const int row = focusedRow();
            if (row < 0) return {};
            const int step = key == RemoteKey::Up ? -1 : 1;
            const int next = nextChoosableRow(row, step);
            if (next < 0) {
                // Keep refused rows below the window (e.g. an unsupported TrueHD
                // original below 6 dubs, F100) discoverable without selecting them.
                const int count = static_cast<int>(entries_.size());
                const int rows = std::min(count, kVisibleRows);
                const int maxStart = std::max(0, count - rows);
                const int shifted = std::clamp(windowStart_ + step, 0, maxStart);
                if (shifted != windowStart_) {
                    windowStart_ = shifted;
                    build(row);
                    animator_.retarget(focusedId(), now);
                }
                return {};
            }
            showRow(next);
            animator_.retarget(focusedId(), now);
            return {};
        }
        case RemoteKey::Enter: {
            const int row = focusedRow();
            if (row < 0) return {};
            return entries_[row].choice;
        }
        case RemoteKey::Back:
            return TrackMenuResult{TrackMenuResult::Kind::Back, -1};
        default:
            return {};
    }
}

} // namespace ui
