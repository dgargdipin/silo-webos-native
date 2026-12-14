#include "ui/detail_screen.hpp"

#include <algorithm>
#include <string>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kSafeX = 88;
constexpr int kTopPadding = 64;
constexpr int kTitleHeight = 64;
constexpr int kLineHeight = 32;
constexpr int kSectionGap = 24;
constexpr int kProgressHeight = 8;
constexpr int kActionHeight = 64;
constexpr std::string_view kVersionTitleId = "detail-versions-title";

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

int versionIndex(std::string_view id) {
    if (id.rfind(VersionPicker::kRowPrefix, 0) != 0) return -1;
    try {
        return std::stoi(std::string(id.substr(VersionPicker::kRowPrefix.size())));
    } catch (const std::exception&) {
        return -1;
    }
}

// "2 audio tracks" / "no audio track": the probe's count, never a guessed
// layout or a title it did not read.
std::string trackCount(int count, const char* singular) {
    if (count == 0) return std::string("no ") + singular + "s";
    if (count == 1) return std::string("1 ") + singular;
    return std::to_string(count) + " " + singular + "s";
}

} // namespace

DetailScreen::DetailScreen(DetailModel model, FrameTime now)
    : model_(std::move(model)), picker_(std::vector<VersionRow>{}) {
    (void)now;
    build({});
    animator_.reset(focus_.focusedId());
}

void DetailScreen::refresh(DetailModel model, FrameTime now) {
    (void)now;
    const std::string keep = focus_.focusedId();
    model_ = std::move(model);
    build(keep);
    animator_.reset(focus_.focusedId());
}

void DetailScreen::build(std::string_view focusId) {
    std::vector<VersionRow> rows;
    rows.reserve(model_.versions.size());
    for (const DetailVersion& version : model_.versions) rows.push_back(version.row);
    picker_ = VersionPicker(std::move(rows));

    root_ = Element{};
    root_.id = "detail-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kTopPadding, kSafeX, 0};
    root_.style.gap = kSectionGap;

    root_.children.push_back(label("detail-title", model_.title, kTitleHeight));

    // Resume state: the stored point when there is one, otherwise the fact
    // that nothing is stored. Neither is presented as "not started".
    Element progress;
    progress.id = "detail-progress-line";
    progress.style.flow = Flow::Column;
    progress.style.gap = 8;
    // A named obstruction replaces the resume line: a position that cannot be
    // carried to this release is not offered, and the reason is on screen.
    const std::string resumeText = !model_.linkProblem.empty()
                                       ? model_.linkProblem
                                       : model_.resumeLabel.empty() ? "No resume point"
                                                                   : model_.resumeLabel;
    progress.children.push_back(label("detail-resume", resumeText, kLineHeight));
    if (model_.progressFraction) {
        const float fraction = std::clamp(*model_.progressFraction, 0.0f, 1.0f);
        Element bar;
        bar.id = "detail-progress";
        bar.style.width = AxisSize{static_cast<int>(fraction * 1200.0f)};
        bar.style.height = AxisSize{kProgressHeight};
        bar.style.background = theme::kProgress;
        progress.children.push_back(std::move(bar));
    }
    root_.children.push_back(std::move(progress));

    graph_ = FocusGraph{};
    Element actions;
    actions.id = "detail-actions";
    actions.style.flow = Flow::Row;
    actions.style.gap = 24;
    actions.style.height = AxisSize{kActionHeight};
    if (!model_.preferredVersionId.empty()) {
        Element play;
        play.type = ElementType::Button;
        play.id = std::string(kPlayId);
        play.text = model_.resumeLabel.empty() ? "Play" : "Resume";
        play.focusable = true;
        play.style.width = AxisSize{240};
        play.style.height = AxisSize{kActionHeight};
        actions.children.push_back(std::move(play));
        graph_.landingOrder.push_back(std::string(kPlayId));
    }
    root_.children.push_back(std::move(actions));

    // The probe's own summary. Absent until an attempt reported it; a fact the
    // probe could not report is named "unknown", never filled from the URI.
    if (model_.probe) {
        const DetailProbe& probe = *model_.probe;
        Element section;
        section.id = "detail-probe";
        section.style.flow = Flow::Column;
        section.style.gap = 4;
        const std::string resolution =
            probe.width > 0 && probe.height > 0
                ? std::to_string(probe.width) + "x" + std::to_string(probe.height)
                : std::string("resolution unknown");
        section.children.push_back(label("detail-probe-video",
                                         std::string(probe.videoCodec.empty() ? "codec unknown"
                                                                              : probe.videoCodec) +
                                             " · " + resolution,
                                         kLineHeight));
        section.children.push_back(
            label("detail-probe-audio", trackCount(probe.audioTracks, "audio track"), kLineHeight));
        section.children.push_back(label("detail-probe-subtitles",
                                         trackCount(probe.subtitleTracks, "subtitle track"),
                                         kLineHeight));
        if (probe.chaptersKnown)
            section.children.push_back(
                label("detail-probe-chapters", trackCount(probe.chapterCount, "chapter"),
                      kLineHeight));
        root_.children.push_back(std::move(section));
    }

    Element versions;
    versions.id = "detail-versions";
    versions.style.flow = Flow::Column;
    versions.style.gap = 8;
    if (picker_.rows().empty()) {
        versions.children.push_back(
            label("detail-no-version", "No saved version for this item", kLineHeight));
    } else {
        versions.children.push_back(label(std::string(kVersionTitleId), "Versions", kLineHeight));
        for (int i = 0; i < static_cast<int>(picker_.rows().size()); ++i) {
            const std::string id = VersionPicker::rowId(i);
            if (picker_.rows()[i].available) {
                graph_.landingOrder.push_back(id);
                versions.children.push_back(picker_.rowElement(i));
                const std::optional<int> up = picker_.nextSelectable(i, -1);
                const std::optional<int> down = picker_.nextSelectable(i, 1);
                graph_.neighbors[id] = Neighbors{
                    up ? VersionPicker::rowId(*up) : std::string(),
                    down ? VersionPicker::rowId(*down) : std::string(), {}, {}};
            } else {
                versions.children.push_back(picker_.rowElement(i));
            }
        }
    }
    root_.children.push_back(std::move(versions));
    root_.children.push_back(label("detail-status", status_, kLineHeight));

    // The action sits above the list; the list walk is the picker's order.
    if (!model_.preferredVersionId.empty()) {
        const std::optional<int> first = picker_.nextSelectable(-1, 1);
        Neighbors& play = graph_.neighbors[std::string(kPlayId)];
        play = Neighbors{{}, first ? VersionPicker::rowId(*first) : std::string(), {}, {}};
        if (first) {
            Neighbors& row = graph_.neighbors[VersionPicker::rowId(*first)];
            row.up = std::string(kPlayId);
        }
    }

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, focusId);
}

const DetailVersion* DetailScreen::versionFor(std::string_view versionId) const {
    for (const DetailVersion& version : model_.versions)
        if (version.row.id == versionId) return &version;
    return nullptr;
}

void DetailScreen::setStatus(const std::string& text) {
    status_ = text;
    if (Element* e = findElement(root_, "detail-status")) e->text = status_;
}

DetailScreen::Result DetailScreen::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Enter: {
            const std::string& id = focus_.focusedId();
            if (id == kPlayId)
                return {Result::Kind::Play, model_.preferredVersionId};
            const int index = versionIndex(id);
            if (const std::optional<std::string> selected = picker_.selectedId(index);
                selected.has_value() && versionFor(*selected) != nullptr)
                return {Result::Kind::Play, *selected};
            return {};
        }
        case RemoteKey::Back:
            return {Result::Kind::Back, {}};
        case RemoteKey::Up:
        case RemoteKey::Down: {
            const Direction direction = key == RemoteKey::Up ? Direction::Up : Direction::Down;
            if (!focus_.move(root_, graph_, direction)) return {};
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        default:
            return {};
    }
}

} // namespace ui
