#include "ui/subtitle_options.hpp"

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kPanelWidth = 540;
constexpr int kPopoverPad = 24;
constexpr int kPopoverBottom = 218;
constexpr int kPopoverRight = 88;
constexpr int kTitleBoxHeight = 34;
constexpr int kRowHeight = 56;
constexpr int kRowGap = 6;
constexpr int kListHeight = 5 * kRowHeight + 4 * kRowGap;
constexpr int kPanelHeight = 2 * kPopoverPad + kTitleBoxHeight + 14 + kListHeight;
constexpr std::string_view kRowIds[] = {
    SubtitleOptions::kDelayId, SubtitleOptions::kSizeId, SubtitleOptions::kOffsetId,
    SubtitleOptions::kBackgroundId, SubtitleOptions::kResetId,
};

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

int rowIndex(std::string_view id) {
    for (int i = 0; i < static_cast<int>(std::size(kRowIds)); ++i)
        if (kRowIds[i] == id) return i;
    return -1;
}

} // namespace

bool SubtitleOptions::enabled(std::string_view id) const {
    if (id == kDelayId || id == kResetId) return true;
    if (id == kSizeId || id == kOffsetId || id == kBackgroundId)
        return model_.styleSupported;
    return false;
}

std::string SubtitleOptions::rowText(std::string_view id) const {
    if (id == kDelayId) return "Delay: " + model_.controls.delayLabel();
    if (id == kSizeId) {
        std::string text = "Size: " + model_.controls.sizeLabel();
        if (!model_.styleSupported && !model_.styleReason.empty())
            text += " - " + model_.styleReason;
        return text;
    }
    if (id == kOffsetId) {
        std::string text = "Vertical offset: " + model_.controls.offsetLabel();
        if (!model_.styleSupported && !model_.styleReason.empty())
            text += " - " + model_.styleReason;
        return text;
    }
    if (id == kBackgroundId) {
        std::string text = "Background: " + model_.controls.backgroundLabel();
        if (!model_.styleSupported && !model_.styleReason.empty())
            text += " - " + model_.styleReason;
        return text;
    }
    return "Reset";
}

void SubtitleOptions::setModel(const SubtitleOptionsModel& model) {
    if (built_ && model.controls == model_.controls &&
        model.styleSupported == model_.styleSupported && model.styleReason == model_.styleReason)
        return;
    model_ = model;
    model_.controls.normalize();
    if (!built_) return;
    build();
}

void SubtitleOptions::open() {
    model_.controls.normalize();
    build();
    // Open on Delay, the always-available timing control.
    showRow(kDelayId, FrameTime{});
    animator_.reset(focusedId());
}

void SubtitleOptions::build() {
    built_ = true;
    const int padTop = std::max(40, theme::kCanvasHeight - kPopoverBottom - kPanelHeight);
    const int padLeft = std::max(40, theme::kCanvasWidth - kPopoverRight - kPanelWidth);
    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{padLeft, padTop, kPopoverRight, kPopoverBottom};

    Element panel;
    panel.id = std::string(kPanelId);
    panel.style.flow = Flow::Column;
    panel.style.width = AxisSize{kPanelWidth};
    panel.style.height = AxisSize{kPanelHeight};
    panel.style.gap = 14;
    panel.style.padding = Insets{kPopoverPad, kPopoverPad, kPopoverPad, kPopoverPad};
    panel.style.decoration = Decoration::Glass;
    panel.style.background = Rgb{30, 32, 40};
    panel.style.opacity = 220;
    panel.style.radius = 36;
    panel.style.borderColor = Rgb{255, 255, 255};
    panel.style.borderAlpha = 48;
    panel.style.borderWidth = 1;
    Element heading = label(std::string(kTitleId), "Subtitle options", 24, TextRole::Heading,
                            false, 1, kTitleBoxHeight);
    heading.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 24);
    heading.style.text.color = Rgb{248, 250, 255};
    panel.children.push_back(std::move(heading));

    Element list;
    list.id = "subtitle-options-list";
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.height = AxisSize{kListHeight};

    graph_ = FocusGraph{};
    for (std::string_view id : kRowIds) {
        const bool on = enabled(id);
        Element row;
        row.type = on ? ElementType::Button : ElementType::Container;
        row.id = std::string(id);
        row.text = rowText(id);
        row.focusable = on;
        row.enabled = on;
        row.style.height = AxisSize{kRowHeight};
        row.style.radius = kRowHeight / 2;
        row.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 19);
        if (on) {
            row.style.background = Rgb{255, 255, 255};
            row.style.opacity = 0;
            row.style.borderAlpha = 0;
        } else {
            row.style.background = theme::refusedRow();
            row.style.opacity = 200;
            row.style.text.color = Rgb{238, 198, 204};
        }
        list.children.push_back(std::move(row));
        if (on) graph_.landingOrder.push_back(std::string(id));
    }
    panel.children.push_back(std::move(list));
    root_.children.push_back(std::move(panel));

    graph_.neighbors.clear();
    for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
        Neighbors neighbors;
        if (i > 0) neighbors.up = graph_.landingOrder[i - 1];
        if (i + 1 < graph_.landingOrder.size()) neighbors.down = graph_.landingOrder[i + 1];
        graph_.neighbors[graph_.landingOrder[i]] = std::move(neighbors);
    }
    solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
    focus_.reconcile(root_, graph_);
}

void SubtitleOptions::showRow(std::string_view id, FrameTime now) {
    if (!enabled(id) || rowIndex(id) < 0) return;
    const std::string previous = focusedId();
    focus_.restore(root_, graph_, id);
    if (previous != focusedId()) animator_.retarget(focusedId(), now);
}

int SubtitleOptions::nextEnabled(int from, int step) const {
    for (int i = from + step; i >= 0 && i < static_cast<int>(std::size(kRowIds)); i += step)
        if (enabled(kRowIds[i])) return i;
    return -1;
}

SubtitleOptionsResult SubtitleOptions::handleKey(RemoteKey key, FrameTime now) {
    SubtitleOptionsResult result;
    result.controls = model_.controls;
    const int current = rowIndex(focus_.focusedId());
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            if (current < 0) return result;
            const int next = nextEnabled(current, key == RemoteKey::Up ? -1 : 1);
            if (next >= 0) showRow(kRowIds[next], now);
            return result;
        }
        case RemoteKey::Left:
        case RemoteKey::Right: {
            if (current < 0) return result;
            const int delta = key == RemoteKey::Right ? 1 : -1;
            const std::string_view id = kRowIds[current];
            if (id == kDelayId) {
                model_.controls.delayMs = player::SubtitleControls::clampDelayMs(
                    model_.controls.delayMs + delta *
                                                  player::SubtitleControls::kDelayStepMs);
            } else if (!model_.styleSupported) {
                return result;
            } else if (id == kSizeId) {
                model_.controls.sizeIndex =
                    player::SubtitleControls::clampIndex(model_.controls.sizeIndex + delta);
            } else if (id == kOffsetId) {
                const int next = (static_cast<int>(model_.controls.offset) + delta + 3) % 3;
                model_.controls.offset = static_cast<player::SubtitleOffset>(next);
            } else if (id == kBackgroundId) {
                const int next = (static_cast<int>(model_.controls.background) + delta + 3) % 3;
                model_.controls.background = static_cast<player::SubtitleBackground>(next);
            } else {
                return result;
            }
            build();
            showRow(id, now);
            result.kind = SubtitleOptionsResult::Kind::Changed;
            result.controls = model_.controls;
            return result;
        }
        case RemoteKey::Enter: {
            if (current < 0) return result;
            const std::string_view id = kRowIds[current];
            if (id == kResetId) {
                model_.controls = player::SubtitleControls{};
                build();
                showRow(id, now);
                result.kind = SubtitleOptionsResult::Kind::Reset;
                result.controls = model_.controls;
                return result;
            }
            // Enter steps a value forward like Right; Left is the way back.
            return handleKey(RemoteKey::Right, now);
        }
        case RemoteKey::Back:
        case RemoteKey::LongPress:
            result.kind = SubtitleOptionsResult::Kind::Back;
            return result;
        default:
            return result;
    }
}

} // namespace ui
