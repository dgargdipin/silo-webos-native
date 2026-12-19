#include "ui/detail_screen.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ui/layout.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kSafeX = 88;
constexpr int kTopPadding = 104;
constexpr int kTitleHeight = 64;
constexpr int kLineHeight = 32;
constexpr int kSectionGap = 24;
constexpr int kProgressHeight = 8;
constexpr int kActionHeight = 64;
constexpr std::string_view kVersionTitleId = "detail-versions-title";

Element action(std::string_view id, std::string text, int width) {
    Element e;
    e.id = std::string(id);
    e.type = ElementType::Button;
    e.text = std::move(text);
    e.focusable = true;
    e.style.centered = true;
    e.style.decoration = Decoration::Action;
    e.style.width = AxisSize{theme::typeScale(width)};
    e.style.height = AxisSize{kActionHeight};
    e.style.text = theme::roleStyle(TextRole::Control, 28);
    return e;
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

// "2 audio tracks" / "no audio track": the probe's count, never a guessed
// layout or a title it did not read.
std::string trackCount(int count, const char* singular) {
    if (count == 0) return std::string("no ") + singular + "s";
    if (count == 1) return std::string("1 ") + singular;
    return std::to_string(count) + " " + singular + "s";
}

std::int64_t parseResumePosition(std::string_view label) {
    // Accepts the local checkpoint wording ("Resume from 41:12",
    // "Resume from 1:02:33") when the caller did not supply nanoseconds.
    const std::size_t space = label.find_last_of(' ');
    if (space != std::string_view::npos) label = label.substr(space + 1);
    std::int64_t parts[3] = {0, 0, 0};
    int count = 0;
    std::size_t start = 0;
    while (start <= label.size() && count < 3) {
        const std::size_t colon = label.find(':', start);
        const std::size_t end = colon == std::string_view::npos ? label.size() : colon;
        if (end == start) return 0;
        std::int64_t value = 0;
        for (std::size_t i = start; i < end; ++i) {
            if (label[i] < '0' || label[i] > '9') return 0;
            value = value * 10 + (label[i] - '0');
        }
        parts[count++] = value;
        if (colon == std::string_view::npos) break;
        start = colon + 1;
    }
    if (count == 2) return (parts[0] * 60 + parts[1]) * 1'000'000'000LL;
    if (count == 3) return (parts[0] * 3600 + parts[1] * 60 + parts[2]) * 1'000'000'000LL;
    return 0;
}

std::string hmsLabel(std::int64_t positionNs) {
    const std::int64_t seconds = positionNs > 0 ? positionNs / 1'000'000'000LL : 0;
    char text[32];
    std::snprintf(text, sizeof text, "%lld:%02lld:%02lld",
                  static_cast<long long>(seconds / 3600),
                  static_cast<long long>((seconds % 3600) / 60),
                  static_cast<long long>(seconds % 60));
    return text;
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

std::optional<std::int64_t> DetailScreen::checkpointPosition() const {
    if (model_.linkProblem.empty()) {
        if (model_.checkpointNs && *model_.checkpointNs > 0) return *model_.checkpointNs;
        if (model_.resumePositionNs > 0) return model_.resumePositionNs;
        // Legacy callers supplied only the explicit local wording. A status
        // label (for example "Ether direct play") parses to nothing.
        if (model_.resumeLabel.rfind(strings::kResumeFromPrefix, 0) == 0) {
            const std::int64_t parsed = parseResumePosition(model_.resumeLabel);
            if (parsed > 0) return parsed;
        }
    }
    return std::nullopt;
}

bool DetailScreen::resumeOfferable() const {
    return model_.linkProblem.empty() && checkpointPosition().has_value();
}

std::string DetailScreen::resumeButtonText() const {
    const std::optional<std::int64_t> position = checkpointPosition();
    if (!resumeOfferable() || !position) return std::string(strings::kPlay);
    return std::string(strings::kResumePrefix) + hmsLabel(*position);
}

void DetailScreen::build(std::string_view focusId) {
    std::vector<VersionRow> rows;
    rows.reserve(model_.versions.size());
    for (const DetailVersion& version : model_.versions) rows.push_back(version.row);
    picker_ = VersionPicker(std::move(rows));
    if (versionsOpen_) {
        buildVersions(focusId);
        return;
    }

    root_ = Element{};
    root_.id = "detail-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kTopPadding, kSafeX, 0};
    root_.style.gap = kSectionGap;
    root_.style.decoration = Decoration::Hero;
    root_.style.artwork = model_.backdropUrl;
    root_.text = model_.title;
    root_.style.text.hidden = true;

    Element heading = label("detail-title", model_.title, kTitleHeight, TextRole::Title, true, 2, 154);
    heading.style.width = AxisSize{1060};
    root_.children.push_back(std::move(heading));
    if (!model_.overview.empty() && !model_.probe) {
        auto summary = label("detail-overview", model_.overview, 24, TextRole::Body, true, 2, 64);
        summary.style.width = AxisSize{880};
        summary.style.text.color = Rgb{205,208,216};
        root_.children.push_back(std::move(summary));
    }

    // Resume state: the stored point when there is one, otherwise the fact
    // that nothing is stored. Neither is presented as "not started".
    Element progress;
    progress.id = "detail-progress-line";
    progress.style.flow = Flow::Column;
    progress.style.gap = 8;
    // A named obstruction replaces the resume line: a position that cannot be
    // carried to this release is not offered, and the reason is on screen.
    const std::string resumeText =
        !model_.linkProblem.empty()
            ? model_.linkProblem
            : model_.resumeLabel.empty()
                  ? (model_.versionsLoading ? "Loading versions…" :
                     checkpointPosition() ? std::string(strings::kResumePrefix) +
                                                hmsLabel(*checkpointPosition())
                                          : std::string(strings::kNoResumePoint))
                  : model_.resumeLabel;
    progress.children.push_back(
        label("detail-resume", resumeText, kLineHeight, TextRole::Body));
    if (model_.progressFraction) {
        const float fraction = std::clamp(*model_.progressFraction, 0.0f, 1.0f);
        Element bar;
        bar.id = "detail-progress";
        bar.style.width = AxisSize{static_cast<int>(fraction * 1200.0f)};
        bar.style.height = AxisSize{kProgressHeight};
        bar.style.background = theme::progress();
        progress.children.push_back(std::move(bar));
    }
    progress.style.height = AxisSize{theme::typeScale(kLineHeight)+16};
    root_.children.push_back(std::move(progress));

    graph_ = FocusGraph{};
    Element actions;
    actions.id = "detail-actions";
    actions.style.flow = Flow::Row;
    actions.style.gap = 24;
    actions.style.height = AxisSize{kActionHeight};
    const bool canPlay = !model_.preferredVersionId.empty();
    const bool offerResume = resumeOfferable();
    if (canPlay) {
        Element play;
        play.type = ElementType::Button;
        play.id = std::string(kPlayId);
        play.text = resumeButtonText();
        play.focusable = true;
        play.style.centered = true;
        play.style.decoration = Decoration::Action;
        play.style.width = AxisSize{offerResume ? theme::typeScale(318) : 216};
        play.style.height = AxisSize{kActionHeight};
        play.style.text = theme::roleStyle(TextRole::Control, 28);
        actions.children.push_back(std::move(play));
        graph_.landingOrder.push_back(std::string(kPlayId));
    }
    if (canPlay && offerResume) {
        Element startOver;
        startOver.type = ElementType::Button;
        startOver.id = std::string(kStartOverId);
        startOver.text = std::string(strings::kStartOver);
        startOver.focusable = true;
        startOver.style.centered = true;
        startOver.style.decoration = Decoration::Action;
        startOver.style.width = AxisSize{theme::typeScale(220)};
        startOver.style.height = AxisSize{kActionHeight};
        startOver.style.text = theme::roleStyle(TextRole::Control, 28);
        actions.children.push_back(std::move(startOver));
        graph_.landingOrder.push_back(std::string(kStartOverId));
    }
    const bool showVersions = !model_.versionsLoading && !picker_.rows().empty();
    if (showVersions) {
        actions.children.push_back(action(kVersionsId, "Versions", 184));
        graph_.landingOrder.push_back(std::string(kVersionsId));
    }
    for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
        auto& neighbors = graph_.neighbors[graph_.landingOrder[i]];
        if (i > 0) neighbors.left = graph_.landingOrder[i - 1];
        if (i + 1 < graph_.landingOrder.size()) neighbors.right = graph_.landingOrder[i + 1];
        if (graph_.landingOrder[i] != kVersionsId && showVersions)
            neighbors.down = std::string(kVersionsId);
        else if (graph_.landingOrder[i] == kVersionsId && i > 0)
            neighbors.up = graph_.landingOrder.front();
    }
    root_.children.push_back(std::move(actions));
    if (picker_.rows().empty() && model_.linkProblem.empty())
        root_.children.push_back(label("detail-no-version", "No saved version for this item",
                                      kLineHeight));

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
                                             " \xC2\xB7 " + resolution,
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
        section.style.height = AxisSize{int(section.children.size())*(theme::typeScale(kLineHeight)+4)};
        root_.children.push_back(std::move(section));
    }

    Element statusLabel = label("detail-status", status_, kLineHeight, TextRole::Body);
    statusLabel.style.text.color = theme::textMuted();
    root_.children.push_back(std::move(statusLabel));
    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, focusId);
}

void DetailScreen::openVersions(FrameTime now) {
    if (versionsOpen_) return;
    (void)now;
    versionsOpen_ = true;
    versionStart_ = 0;
    build({});
    animator_.reset(focus_.focusedId());
}

void DetailScreen::closeVersions() {
    versionsOpen_ = false;
    build(kVersionsId);
    animator_.reset(focus_.focusedId());
}

void DetailScreen::buildVersions(std::string_view focusId) {
    root_ = Element{};
    root_.id = "versions-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, 64, kSafeX, 36};
    root_.style.gap = 16;
    root_.style.background = theme::surface();
    root_.children.push_back(label(std::string(kVersionTitleId), "Versions", 54,
                                  TextRole::Title, false, 1, 70));
    root_.children.push_back(label("detail-title", model_.title, 28,
                                  TextRole::Body, false, 1, 38));
    root_.children.push_back(action(kVersionsBackId, "Back", 144));

    graph_ = FocusGraph{};
    const std::string back(kVersionsBackId);
    graph_.landingOrder.push_back(back);
    const auto stableRowId = [this](int index) {
        return VersionPicker::rowIdFor(picker_.rows()[index].id);
    };
    const int count = static_cast<int>(picker_.rows().size());
    const int pageSize = theme::largeText() ? 8 : 9;
    const auto first = picker_.nextSelectable(-1, 1);
    const std::string firstId = first ? stableRowId(*first) : back;
    std::string targetId = focusId.empty() ? firstId : std::string(focusId);
    int targetRow = -1;
    for (int i = 0; i < count; ++i)
        if (picker_.rows()[i].available && stableRowId(i) == targetId) targetRow = i;
    if (targetRow < 0) {
        targetId = back; // never transfer selection to a newly available edition
    } else {
        versionStart_ = std::clamp(versionStart_, std::max(0, targetRow - pageSize + 1), targetRow);
    }
    versionStart_ = std::clamp(versionStart_, 0, std::max(0, count - pageSize));
    const int end = std::min(count, versionStart_ + pageSize);

    Element versions;
    versions.id = "versions-list";
    versions.style.flow = Flow::Column;
    versions.style.width = AxisSize{1450};
    versions.style.gap = 8;
    versions.children.push_back(label("versions-count",
        count == 0 ? "No versions available"
                   : std::to_string(versionStart_ + 1) + "–" + std::to_string(end) + " of " +
                         std::to_string(count), 24, TextRole::Caption, false, 1, 36));
    for (int i = versionStart_; i < end; ++i) {
        versions.children.push_back(picker_.rowElement(i));
        if (!picker_.rows()[i].available) continue;
        const auto up = picker_.nextSelectable(i, -1);
        const auto down = picker_.nextSelectable(i, 1);
        const auto id = stableRowId(i);
        graph_.landingOrder.push_back(id);
        graph_.neighbors[id] = Neighbors{up ? stableRowId(*up) : back,
                                        down ? stableRowId(*down) : std::string(), {}, {}};
    }
    if (first) graph_.neighbors[back].down = firstId;
    root_.children.push_back(std::move(versions));
    auto statusLabel = label("detail-status", status_, kLineHeight, TextRole::Body, true, 2, 70);
    statusLabel.style.text.color = theme::textMuted();
    root_.children.push_back(std::move(statusLabel));
    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, targetId);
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
            const std::optional<std::int64_t> checkpoint = checkpointPosition();
            if (!versionsOpen_ && id == kVersionsId) {
                openVersions(now);
                return {Result::Kind::OpenVersions, {}};
            }
            if (versionsOpen_ && id == kVersionsBackId) {
                closeVersions();
                return {Result::Kind::CloseVersions, {}};
            }
            if (id == kPlayId) {
                Result result{Result::Kind::Play, model_.preferredVersionId};
                if (checkpoint) {
                    result.intent = media::PlayIntent::ResumeExact;
                    result.checkpointNs = *checkpoint;
                }
                return result;
            }
            if (id == kStartOverId && resumeOfferable()) {
                Result result{Result::Kind::StartOver, model_.preferredVersionId};
                result.intent = media::PlayIntent::StartOver;
                result.checkpointNs = 0;
                return result;
            }
            if (const std::optional<std::string> selected = picker_.selectedIdForRow(id);
                versionsOpen_ && selected.has_value() && versionFor(*selected) != nullptr) {
                Result result{Result::Kind::Play, *selected};
                if (checkpoint && *selected == model_.preferredVersionId) {
                    result.intent = media::PlayIntent::ResumeExact;
                    result.checkpointNs = *checkpoint;
                }
                return result;
            }
            return {};
        }
        case RemoteKey::Back:
            if (versionsOpen_) {
                closeVersions();
                return {Result::Kind::CloseVersions, {}};
            }
            return {Result::Kind::Back, {}};
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            const Direction direction = key == RemoteKey::Up      ? Direction::Up
                                        : key == RemoteKey::Down  ? Direction::Down
                                        : key == RemoteKey::Left  ? Direction::Left
                                                                  : Direction::Right;
            const auto link = graph_.neighbors.find(focus_.focusedId());
            if (link != graph_.neighbors.end() &&
                (direction == Direction::Up || direction == Direction::Down)) {
                const auto target = direction == Direction::Up ? link->second.up : link->second.down;
                if (!target.empty() && !findElement(root_,target)) {
                    build(target);
                    animator_.retarget(focus_.focusedId(),now);
                    return {};
                }
            }
            if (!focus_.move(root_, graph_, direction)) return {};
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        default:
            return {};
    }
}

} // namespace ui
