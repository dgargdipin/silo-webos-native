#include "ui/detail_screen.hpp"

#include <algorithm>
#include <cmath>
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
constexpr int kVersionRowHeight = 76;
constexpr int kVersionRowGap = 10;
constexpr int kVersionRowPitch = kVersionRowHeight + kVersionRowGap;
constexpr int kVersionViewportPadY = 10;
constexpr std::chrono::milliseconds kVersionScrollDuration{220};
constexpr std::string_view kVersionTitleId = "detail-versions-title";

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

bool isPlayableVersionId(std::string_view versionId) {
    return !versionId.empty() && versionId != "ether:live-versions" &&
           versionId != "ether:empty" && versionId != "ether:pending" &&
           versionId.rfind("ether-episode:", 0) != 0 &&
           versionId.rfind("ether-season:", 0) != 0;
}

bool isGroupableEtherVersion(std::string_view versionId) {
    return isPlayableVersionId(versionId) && versionId != "ether:auto" &&
           versionId.rfind("ether:", 0) == 0;
}

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back((c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : char(c));
    }
    return out;
}

bool isWordChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool hasToken(std::string_view haystack, std::string_view needle) {
    std::size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        const bool leftOk = pos == 0 || !isWordChar(haystack[pos - 1]);
        const std::size_t end = pos + needle.size();
        const bool rightOk = end == haystack.size() || !isWordChar(haystack[end]);
        if (leftOk && rightOk) return true;
        pos = pos + 1;
    }
    return false;
}

struct VersionCategory {
    std::string key;
    std::string title;
    int rankScore = 0;
};

std::optional<VersionCategory> classifyVersionCategory(std::string_view label) {
    const std::string low = toLowerAscii(label);
    std::string res;
    int resRank = 0;
    // Check explicit pixel heights before "uhd" so "UHD BluRay 1080p" downscales
    // land in 1080p instead of 2160p.
    if (hasToken(low, "2160p") || hasToken(low, "4k")) {
        res = "2160p";
        resRank = 400;
    } else if (hasToken(low, "1440p") || hasToken(low, "2k")) {
        res = "1440p";
        resRank = 300;
    } else if (hasToken(low, "1080p") || hasToken(low, "fhd")) {
        res = "1080p";
        resRank = 200;
    } else if (hasToken(low, "720p")) {
        res = "720p";
        resRank = 100;
    } else if (hasToken(low, "480p") || hasToken(low, "576p")) {
        res = "SD";
        resRank = 50;
    } else if (hasToken(low, "uhd")) {
        res = "2160p";
        resRank = 400;
    }

    std::string hdr;
    int hdrRank = 0;
    if (low.find("dolby vision") != std::string::npos || hasToken(low, "dovi") ||
        hasToken(low, "dv")) {
        hdr = "Dolby Vision";
        hdrRank = 30;
    } else if (low.find("hdr10+") != std::string::npos || hasToken(low, "hdr10p") ||
               low.find("hdr10plus") != std::string::npos) {
        hdr = "HDR10+";
        hdrRank = 20;
    } else if (hasToken(low, "hdr10") || hasToken(low, "hdr")) {
        hdr = "HDR10";
        hdrRank = 10;
    }

    std::string src;
    int srcRank = 0;
    if (low.find("remux") != std::string::npos) {
        src = "Remux";
        srcRank = 5;
    } else if (low.find("bluray") != std::string::npos || low.find("blu-ray") != std::string::npos ||
               low.find("blu ray") != std::string::npos || hasToken(low, "bdrip") ||
               hasToken(low, "brrip")) {
        src = "BluRay";
        srcRank = 4;
    } else if (low.find("web-dl") != std::string::npos || hasToken(low, "webdl")) {
        src = "WEB-DL";
        srcRank = 3;
    } else if (low.find("webrip") != std::string::npos || low.find("web-rip") != std::string::npos ||
               hasToken(low, "web")) {
        src = "WEBRip";
        srcRank = 2;
    } else if (hasToken(low, "hdtv")) {
        src = "HDTV";
        srcRank = 1;
    }

    if (res.empty() && hdr.empty() && src.empty()) return std::nullopt;

    std::string title;
    auto add = [&title](const std::string& p) {
        if (p.empty()) return;
        if (!title.empty()) title += " \xC2\xB7 ";
        title += p;
    };
    add(res);
    add(hdr);
    add(src);
    return VersionCategory{res + "|" + hdr + "|" + src, std::move(title),
                           resRank + hdrRank + srcRank};
}

std::string shortBestSummary(std::string_view label) {
    const std::size_t nl = label.find('\n');
    const std::string_view head = nl != std::string_view::npos ? label.substr(0, nl) : label;
    std::string_view pick = (nl != std::string_view::npos && nl + 1 < label.size())
                                ? label.substr(nl + 1)
                                : label;
    const bool uncached = toLowerAscii(head).find("uncached") != std::string::npos;
    std::string out = uncached ? "[Uncached] " : "";
    const std::size_t maxLen = uncached ? 80 : 92;
    if (pick.size() > maxLen) {
        out.append(pick.substr(0, maxLen - 3));
        out += "\xE2\x80\xA6";
    } else {
        out.append(pick);
    }
    return out;
}

std::string normalizedReleaseLine(std::string_view label) {
    const std::size_t nl = label.find('\n');
    if (nl == std::string_view::npos || nl + 1 >= label.size()) return {};
    std::string_view line = label.substr(nl + 1);
    std::string out;
    out.reserve(line.size());
    bool prevSpace = false;
    for (unsigned char c : line) {
        const char lc = (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : char(c);
        if ((lc >= 'a' && lc <= 'z') || (lc >= '0' && lc <= '9')) {
            out.push_back(lc);
            prevSpace = false;
        } else if (!prevSpace && !out.empty()) {
            out.push_back(' ');
            prevSpace = true;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

constexpr std::string_view kGroupIdPrefix = "version-group:";

} // namespace

DetailScreen::DetailScreen(DetailModel model, FrameTime now)
    : model_(std::move(model)), picker_(std::vector<VersionRow>{}), lastItemId_(model_.itemId) {
    build({}, false, now);
    animator_.reset(focus_.focusedId());
}

void DetailScreen::refresh(DetailModel model, FrameTime now) {
    std::string keep = focus_.focusedId();
    const bool itemChanged = model.itemId != lastItemId_;
    lastItemId_ = model.itemId;
    model_ = std::move(model);
    if (itemChanged) {
        activeVersionGroupKey_.clear();
        versionStart_ = 0;
        episodeGlideActive_ = false;
        keep.clear();
    }
    if (model_.isSeriesView && !initialSeriesFocusDone_ && !model_.primaryEpisodeId.empty()) {
        initialSeriesFocusDone_ = true;
        if (keep.empty() || keep.rfind("detail-season:", 0) == 0) {
            // When auto-prefetched episodes finish loading for the first time,
            // land focus on the primary Play/Resume CTA.
            keep = std::string(kPlayId);
        }
    }
    // When Detail opens cold, placeholder rows ("Find all versions" / pending)
    // may briefly hold initial focus before real versions and Play/Resume load.
    // Promote focus to the primary Play/Resume CTA once playable versions arrive
    // instead of stranding focus at the bottom of the version list.
    if (!model_.isSeriesView && !model_.preferredVersionId.empty()) {
        const std::string liveRow = VersionPicker::rowIdFor("ether:live-versions");
        const std::string pendingRow = VersionPicker::rowIdFor("ether:pending");
        const std::string emptyRow = VersionPicker::rowIdFor("ether:empty");
        if (keep.empty() || keep == liveRow || keep == pendingRow || keep == emptyRow) {
            keep = std::string(kPlayId);
            versionStart_ = 0;
        }
    }
    build(keep, false, now);
    animator_.reset(focus_.focusedId());
}

float DetailScreen::versionTrackY(FrameTime now) const {
    if (!versionScrollActive_ || theme::reducedMotion()) return versionScrollTo_;
    const float elapsedMs =
        std::chrono::duration<float, std::milli>(now - versionScrollStart_).count();
    const float t = std::clamp(elapsedMs / float(kVersionScrollDuration.count()), 0.0f, 1.0f);
    // Quintic ease-out matches FocusAnimator's settle curve for silky tvOS scrolling.
    const float u = 1.0f - t;
    const float eased = 1.0f - u * u * u * u * u;
    return versionScrollFrom_ + (versionScrollTo_ - versionScrollFrom_) * eased;
}

float DetailScreen::versionScrollOffsetPx(FrameTime now) const {
    if (!versionScrollActive_ || theme::reducedMotion()) {
        return versionScrollTo_ + float(versionRenderStart_) * float(kVersionRowPitch);
    }
    return versionTrackY(now) + float(versionRenderStart_) * float(kVersionRowPitch);
}

FocusPose DetailScreen::pose(std::string_view id, FrameTime now) const {
    FocusPose p = animator_.pose(id, now);
    if (episodeGlideActive_ && id == "detail-episodes-shelf" && !theme::reducedMotion()) {
        constexpr float kEpGlideMs = 200.0f;
        const float el =
            std::chrono::duration<float, std::milli>(now - episodeGlideStart_).count();
        if (el < kEpGlideMs) {
            const float u = 1.0f - std::clamp(el / kEpGlideMs, 0.0f, 1.0f);
            p.offsetX += episodeGlideFromX_ * (u * u * u * u * u);
        }
    }
    if (id.rfind(VersionPicker::kRowPrefix, 0) == 0) {
        // Wide full-width list rows should highlight with a restrained micro-scale
        // and soft shadow (not the 1.08x poster zoom that blows out horizontal
        // margins and overlaps neighboring rows), plus smooth vertical scroll.
        p.scale = 1.0f + (p.scale - 1.0f) * 0.125f;
        p.liftPx = 0.0f;
        p.shadowOffsetPx *= 0.35f;
        p.offsetY = versionScrollOffsetPx(now);
    }
    return p;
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

std::optional<std::int64_t> DetailScreen::versionResumePosition() const {
    if (const std::optional<std::int64_t> cp = checkpointPosition()) return cp;
    if (model_.alternateResumeNs && *model_.alternateResumeNs > 0)
        return *model_.alternateResumeNs;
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
    build(focusId, false, FrameTime{});
}

void DetailScreen::rebuildVersionDisplayRows() {
    versionGroups_.clear();
    std::vector<VersionRow> rows;
    rows.reserve(model_.versions.size());

    // Build category buckets for explicit Ether versions, leaving Auto, the
    // pinned/overridden version (own standalone slot), non-Ether local rows,
    // unavailable rows, and helper rows ungrouped.
    std::vector<std::size_t> standaloneTop;
    std::vector<std::size_t> standaloneAutoAfter;
    std::vector<std::size_t> standaloneBottom;
    std::vector<std::size_t> singleFallback;
    // Keep the pinned/overridden version in its own standalone slot so it is
    // never buried inside a category group, and avoid repeating the exact same
    // release title inside its category group.
    std::string pinnedNormRelease;
    for (const DetailVersion& v : model_.versions) {
        if (v.row.available && isGroupableEtherVersion(v.row.id) &&
            !model_.preferredVersionId.empty() && v.row.id == model_.preferredVersionId) {
            pinnedNormRelease = normalizedReleaseLine(v.row.label);
            break;
        }
    }
    for (std::size_t i = 0; i < model_.versions.size(); ++i) {
        const DetailVersion& v = model_.versions[i];
        if (!v.row.available) {
            standaloneBottom.push_back(i);
            continue;
        }
        if (v.row.id == "ether:auto") {
            if (i == 0)
                standaloneTop.push_back(i);
            else
                standaloneAutoAfter.push_back(i);
            continue;
        }
        if (v.row.id == "ether:live-versions" || v.row.id == "ether:empty" ||
            v.row.id == "ether:pending") {
            standaloneBottom.push_back(i);
            continue;
        }
        if (!isGroupableEtherVersion(v.row.id)) {
            standaloneTop.push_back(i);
            continue;
        }
        if (!model_.preferredVersionId.empty() && v.row.id == model_.preferredVersionId) {
            standaloneTop.push_back(i);
            continue;
        }
        if (!pinnedNormRelease.empty() && normalizedReleaseLine(v.row.label) == pinnedNormRelease) {
            continue;
        }
        const std::optional<VersionCategory> cat = classifyVersionCategory(v.row.label);
        if (!cat) {
            singleFallback.push_back(i);
            continue;
        }
        auto it = std::find_if(versionGroups_.begin(), versionGroups_.end(),
                               [&](const DisplayVersionGroup& g) { return g.key == cat->key; });
        if (it == versionGroups_.end()) {
            DisplayVersionGroup g;
            g.key = cat->key;
            g.title = cat->title;
            g.rankScore = cat->rankScore;
            g.memberIndices.push_back(i);
            versionGroups_.push_back(std::move(g));
        } else {
            it->memberIndices.push_back(i);
        }
    }

    std::stable_sort(versionGroups_.begin(), versionGroups_.end(),
                     [](const DisplayVersionGroup& a, const DisplayVersionGroup& b) {
                         return a.rankScore > b.rankScore;
                     });

    // If the viewer drilled into a group that still exists, show all its members.
    if (!activeVersionGroupKey_.empty()) {
        auto it = std::find_if(versionGroups_.begin(), versionGroups_.end(),
                               [&](const DisplayVersionGroup& g) {
                                   return g.key == activeVersionGroupKey_;
                               });
        if (it != versionGroups_.end() && it->memberIndices.size() >= 2) {
            for (std::size_t idx : it->memberIndices) rows.push_back(model_.versions[idx].row);
            picker_ = VersionPicker(std::move(rows));
            return;
        }
        activeVersionGroupKey_.clear();
    }

    for (std::size_t idx : standaloneTop) rows.push_back(model_.versions[idx].row);
    for (const DisplayVersionGroup& g : versionGroups_) {
        if (g.memberIndices.size() == 1) {
            rows.push_back(model_.versions[g.memberIndices.front()].row);
            continue;
        }
        const DetailVersion& best = model_.versions[g.memberIndices.front()];
        VersionRow row;
        row.id = std::string(kGroupIdPrefix) + g.key;
        row.available = true;
        row.label = g.title + "   \xC2\xB7   " + std::to_string(g.memberIndices.size()) +
                    " options   \xC2\xB7   Hold OK to browse\nBest: " +
                    shortBestSummary(best.row.label);
        rows.push_back(std::move(row));
    }
    for (std::size_t idx : singleFallback) rows.push_back(model_.versions[idx].row);
    for (std::size_t idx : standaloneAutoAfter) rows.push_back(model_.versions[idx].row);
    for (std::size_t idx : standaloneBottom) rows.push_back(model_.versions[idx].row);
    picker_ = VersionPicker(std::move(rows));
}

const DetailScreen::DisplayVersionGroup* DetailScreen::versionGroupForRow(
    std::string_view selectedId) const {
    if (selectedId.rfind(kGroupIdPrefix, 0) != 0) return nullptr;
    const std::string_view key = selectedId.substr(kGroupIdPrefix.size());
    for (const DisplayVersionGroup& g : versionGroups_)
        if (g.key == key) return &g;
    return nullptr;
}

// Keep unfocused rows crisp and scannable (single line), and reveal the full
// release preview + group action on the focused row.
static void updateVersionLabels(Element& root, std::string_view focused) {
    auto* viewport = findElement(root, "detail-versions-viewport");
    if (!viewport) return;
    for (auto& row : viewport->children) {
        if (!row.focusable) continue;
        const auto newline = row.text.find('\n');
        if (newline == std::string::npos) continue;
        const bool group = row.text.compare(newline, 7, "\nBest: ") == 0;
        const bool isFocused = row.id == focused;
        row.displayText = row.text.substr(0, isFocused ? std::string::npos : newline);
        if (group && !isFocused) {
            const auto hint = row.displayText.find("   \xC2\xB7   Hold OK");
            if (hint != std::string::npos) row.displayText.resize(hint);
        }
        if (row.displayText.starts_with("Auto \xC2\xB7 "))
            row.displayText.replace(0, 4, "Automatic");
    }
}

void DetailScreen::build(std::string_view focusId, bool animateScroll, FrameTime now) {
    if (model_.isSeriesView) {
        buildSeriesView(focusId);
        return;
    }
    rebuildVersionDisplayRows();

    root_ = Element{};
    root_.id = "detail-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kTopPadding, kSafeX, 0};
    root_.style.gap = kSectionGap;
    root_.style.decoration = Decoration::Hero;
    root_.style.artwork = model_.backdropUrl;
    root_.text = model_.title;
    root_.style.text.hidden = true;

    const bool hasLogo = !model_.logoUrl.empty();
    const bool longTitle = model_.title.size() > 26;
    Element heading = label("detail-title", model_.title, longTitle ? 56 : 68, TextRole::Title,
                            true, longTitle ? 2 : 1,
                            hasLogo ? 96 : (longTitle ? 140 : 82));
    heading.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold,
                                              longTitle ? 56 : 68, true, longTitle ? 2 : 1);
    heading.style.text.color = theme::kTextPrimary;
    if (hasLogo) {
        heading.style.decoration = Decoration::Logo;
        heading.style.artwork = model_.logoUrl;
    }
    heading.style.width = AxisSize{1040};
    root_.children.push_back(std::move(heading));

    if (!model_.metadataLine.empty() || !model_.ratings.empty()) {
        Element metaRow;
        metaRow.id = "detail-metadata-row";
        metaRow.style.flow = Flow::Row;
        metaRow.style.gap = 10;
        metaRow.style.height = AxisSize{theme::typeScale(34)};
        metaRow.style.padding = Insets{0, 2, 0, 2};
        int pillsW = 0;
        const std::size_t n = std::min<std::size_t>(model_.ratings.size(), 3);
        for (std::size_t ri = 0; ri < n; ++ri) {
            const RatingChip& rc = model_.ratings[ri];
            Element pill;
            pill.id = "detail-rating-" + std::to_string(ri);
            pill.type = ElementType::Label;
            pill.text = rc.label;
            pill.style.centered = true;
            const int pw = std::max(72, int(rc.label.size()) * 9 + 24);
            pill.style.width = AxisSize{pw};
            pill.style.height = AxisSize{theme::typeScale(28)};
            pill.style.radius = 7;
            pill.style.opacity = 228;
            pill.style.borderWidth = 1;
            pill.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 14);
            if (rc.source == "imdb") {
                pill.style.background = Rgb{46, 38, 18};
                pill.style.borderColor = Rgb{245, 197, 24};
                pill.style.borderAlpha = 130;
                pill.style.text.color = Rgb{252, 216, 78};
            } else if (rc.source == "rt_critic") {
                const bool fresh = rc.score >= 60;
                pill.style.background = fresh ? Rgb{52, 22, 24} : Rgb{38, 42, 34};
                pill.style.borderColor = fresh ? Rgb{242, 78, 78} : Rgb{156, 178, 132};
                pill.style.borderAlpha = 128;
                pill.style.text.color = fresh ? Rgb{255, 152, 146} : Rgb{198, 216, 176};
            } else if (rc.source == "mal" || rc.source == "anilist") {
                pill.style.background = Rgb{20, 34, 56};
                pill.style.borderColor = Rgb{96, 165, 250};
                pill.style.borderAlpha = 128;
                pill.style.text.color = Rgb{164, 212, 255};
            } else if (rc.source == "rt_audience") {
                pill.style.background = Rgb{46, 34, 20};
                pill.style.borderColor = Rgb{251, 191, 36};
                pill.style.borderAlpha = 104;
                pill.style.text.color = Rgb{252, 218, 134};
            } else {
                pill.style.background = Rgb{28, 34, 46};
                pill.style.borderColor = Rgb{148, 163, 184};
                pill.style.borderAlpha = 92;
                pill.style.text.color = Rgb{220, 228, 242};
            }
            metaRow.children.push_back(std::move(pill));
            pillsW += pw + 10;
        }
        if (!model_.metadataLine.empty()) {
            Element meta = label("detail-metadata", model_.metadataLine, 21, TextRole::Caption,
                                 false, 1, 28);
            meta.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 21);
            meta.style.text.color = Rgb{198, 208, 226};
            meta.style.width = AxisSize{std::max(240, 1040 - pillsW)};
            metaRow.children.push_back(std::move(meta));
        }
        root_.children.push_back(std::move(metaRow));
    }

    if (!model_.overview.empty() && !model_.probe) {
        auto summary = label("detail-overview", model_.overview, 21, TextRole::Body, true, 2, 60);
        summary.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 21, true, 2);
        summary.style.width = AxisSize{820};
        summary.style.text.color = Rgb{216, 220, 230};
        root_.children.push_back(std::move(summary));
    }

    const bool isDevStatusJargon =
        model_.resumeLabel == "Ether catalogue" || model_.resumeLabel == "Ether direct play" ||
        model_.resumeLabel == "Ether edition";
    const std::string resumeText =
        !model_.linkProblem.empty()
            ? model_.linkProblem
            : (!model_.resumeLabel.empty() && !isDevStatusJargon)
                  ? model_.resumeLabel
                  : (checkpointPosition() ? std::string(strings::kResumePrefix) +
                                                hmsLabel(*checkpointPosition())
                                          : (model_.metadataLine.empty()
                                                 ? std::string(strings::kNoResumePoint)
                                                 : std::string()));
    const bool showProgressBlock =
        !resumeText.empty() || (model_.progressFraction && *model_.progressFraction > 0.0f);
    if (showProgressBlock) {
        Element progress;
        progress.id = "detail-progress-line";
        progress.style.flow = Flow::Column;
        progress.style.gap = 8;
        if (!resumeText.empty()) {
            Element resLabel = label("detail-resume", resumeText, 20, TextRole::Caption, false, 1, 28);
            resLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 20);
            resLabel.style.text.color =
                !model_.linkProblem.empty() ? theme::kDanger : Rgb{192, 206, 228};
            progress.children.push_back(std::move(resLabel));
        }
        if (model_.progressFraction && *model_.progressFraction > 0.0f) {
            const float fraction = std::clamp(*model_.progressFraction, 0.0f, 1.0f);
            Element track;
            track.id = "detail-progress-track";
            track.style.width = AxisSize{360};
            track.style.height = AxisSize{5};
            track.style.radius = 3;
            track.style.background = Rgb{255, 255, 255};
            track.style.opacity = 64;
            track.style.flow = Flow::Row;
            Element bar;
            bar.id = "detail-progress";
            bar.style.width = AxisSize{std::max(6, static_cast<int>(fraction * 360.0f))};
            bar.style.height = AxisSize{5};
            bar.style.radius = 3;
            bar.style.background = theme::progress();
            track.children.push_back(std::move(bar));
            progress.children.push_back(std::move(track));
        }
        progress.style.height = AxisSize{
            (!resumeText.empty() ? theme::typeScale(28) : 0) +
            ((model_.progressFraction && *model_.progressFraction > 0.0f) ? 14 : 0)};
        root_.children.push_back(std::move(progress));
    }

    graph_ = FocusGraph{};
    Element actions;
    actions.id = "detail-actions";
    actions.style.flow = Flow::Row;
    actions.style.gap = 18;
    actions.style.height = AxisSize{kActionHeight};
    const bool canPlay = !model_.preferredVersionId.empty();
    const bool offerResume = resumeOfferable();
    std::vector<std::string> actionIds;
    if (canPlay) {
        Element play;
        play.type = ElementType::Button;
        play.id = std::string(kPlayId);
        play.text = resumeButtonText();
        if (offerResume && resumeText.starts_with("Resume")) play.displayText = "Resume";
        play.focusable = true;
        play.style.centered = true;
        play.style.decoration = Decoration::Glass;
        play.style.icon = IconKind::Play;
        play.style.iconSize = 22;
        play.style.radius = kActionHeight / 2;
        play.style.background = Rgb{255, 255, 255};
        play.style.opacity = 62;
        play.style.borderColor = Rgb{255, 255, 255};
        play.style.borderAlpha = 96;
        play.style.borderWidth = 1;
        play.style.width = AxisSize{offerResume && play.displayText.empty() ? theme::typeScale(324) : 216};
        play.style.height = AxisSize{kActionHeight};
        play.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 24);
        actions.children.push_back(std::move(play));
        graph_.landingOrder.push_back(std::string(kPlayId));
        actionIds.push_back(std::string(kPlayId));
    }
    if (canPlay && offerResume) {
        Element startOver;
        startOver.type = ElementType::Button;
        startOver.id = std::string(kStartOverId);
        startOver.text = std::string(strings::kStartOver);
        startOver.focusable = true;
        startOver.style.centered = true;
        startOver.style.decoration = Decoration::Glass;
        startOver.style.icon = IconKind::Restart;
        startOver.style.iconSize = 21;
        startOver.style.radius = kActionHeight / 2;
        startOver.style.background = Rgb{255, 255, 255};
        startOver.style.opacity = 32;
        startOver.style.borderColor = Rgb{255, 255, 255};
        startOver.style.borderAlpha = 46;
        startOver.style.borderWidth = 1;
        startOver.style.width = AxisSize{theme::typeScale(226)};
        startOver.style.height = AxisSize{kActionHeight};
        startOver.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
        actions.children.push_back(std::move(startOver));
        graph_.landingOrder.push_back(std::string(kStartOverId));
        actionIds.push_back(std::string(kStartOverId));
    }
    if (!model_.seriesId.empty()) {
        Element allEpisodes;
        allEpisodes.type = ElementType::Button;
        allEpisodes.id = std::string(kAllEpisodesId);
        allEpisodes.text = "All Episodes";
        allEpisodes.focusable = true;
        allEpisodes.style.centered = true;
        allEpisodes.style.decoration = Decoration::Glass;
        allEpisodes.style.icon = IconKind::Chapters;
        allEpisodes.style.iconSize = 21;
        allEpisodes.style.radius = kActionHeight / 2;
        allEpisodes.style.background = Rgb{255, 255, 255};
        allEpisodes.style.opacity = 32;
        allEpisodes.style.borderColor = Rgb{255, 255, 255};
        allEpisodes.style.borderAlpha = 46;
        allEpisodes.style.borderWidth = 1;
        allEpisodes.style.width = AxisSize{theme::typeScale(238)};
        allEpisodes.style.height = AxisSize{kActionHeight};
        allEpisodes.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
        actions.children.push_back(std::move(allEpisodes));
        graph_.landingOrder.push_back(std::string(kAllEpisodesId));
        actionIds.push_back(std::string(kAllEpisodesId));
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

    // Constrain Versions to a refined left-aligned column (~1040 px) so the
    // cinematic hero artwork breathes cleanly across the right half of the OLED.
    Element versions;
    versions.id = "detail-versions";
    versions.style.flow = Flow::Column;
    versions.style.gap = 10;
    versions.style.width = AxisSize{1040};
    if (picker_.rows().empty()) {
        versions.children.push_back(
            label("detail-no-version", "No saved version for this item", kLineHeight));
    } else {
        Element vhead = label(std::string(kVersionTitleId),
                              model_.sectionTitle.empty() ? "Versions" : model_.sectionTitle,
                              26, TextRole::Heading, false, 1, 36);
        vhead.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 26);
        if (!activeVersionGroupKey_.empty()) {
            for (const DisplayVersionGroup& g : versionGroups_) {
                if (g.key == activeVersionGroupKey_) {
                    vhead.text = g.title;
                    break;
                }
            }
        }
        versions.children.push_back(std::move(vhead));
        const auto stableRowId = [this](int index) {
            return VersionPicker::rowIdFor(picker_.rows()[index].id);
        };
        // Exact budget: header (36+10) + bottom status margin (76).
        // Each version row is 76 px + 10 px gap = 86 px.
        int room = 1080 - kTopPadding - 46 - 76;
        for (const auto& child : root_.children)
            room -= child.style.height.px.value_or(0) + kSectionGap;
        const int count = int(picker_.rows().size());
        const int visible = std::max(1, std::min({5, count, room / kVersionRowPitch}));
        int target = canPlay ? 0 : picker_.nextSelectable(-1, 1).value_or(0);
        for (int i = 0; i < count; ++i)
            if (stableRowId(i) == focusId && picker_.rows()[i].available) target = i;
        const int oldStart = std::clamp(versionStart_, 0, std::max(0, count - visible));
        const float curRow0Y = animateScroll ? versionTrackY(now) : -float(oldStart * kVersionRowPitch);
        versionStart_ = std::clamp(versionStart_, std::max(0, target - visible + 1), target);
        versionStart_ = std::min(versionStart_, std::max(0, count - visible));
        const float targetRow0Y = -float(versionStart_ * kVersionRowPitch);
        if (animateScroll && !theme::reducedMotion() && std::abs(targetRow0Y - curRow0Y) > 0.5f) {
            versionScrollFrom_ = curRow0Y;
            versionScrollTo_ = targetRow0Y;
            versionScrollStart_ = now;
            versionScrollActive_ = true;
        } else {
            versionScrollFrom_ = targetRow0Y;
            versionScrollTo_ = targetRow0Y;
            versionScrollActive_ = false;
        }
        int renderStart = versionStart_;
        int renderEnd = std::min(count, versionStart_ + visible);
        if (versionScrollActive_) {
            const float minY = std::min(versionScrollFrom_, versionScrollTo_);
            const float maxY = std::max(versionScrollFrom_, versionScrollTo_);
            renderStart = std::clamp(int(std::floor(-maxY / float(kVersionRowPitch))), 0, count - 1);
            renderEnd = std::clamp(
                int(std::ceil((-minY + float(visible * kVersionRowPitch)) / float(kVersionRowPitch))),
                renderStart + 1, count);
        }
        versionRenderStart_ = renderStart;
        if (count > visible)
            versions.children.front().text += "   " + std::to_string(versionStart_ + 1) +
                "\xE2\x80\x93" + std::to_string(std::min(count, versionStart_ + visible)) +
                " of " + std::to_string(count);
        if (!activeVersionGroupKey_.empty()) {
            versions.children.front().text += "   \xC2\xB7   Back for groups";
        }
        if (versionResumePosition().has_value()) {
            bool hasDirectPlayable = false;
            bool hasGroupRow = false;
            for (const VersionRow& r : picker_.rows()) {
                if (!r.available) continue;
                if (r.id.rfind(kGroupIdPrefix, 0) == 0) {
                    hasGroupRow = true;
                } else if (isPlayableVersionId(r.id)) {
                    hasDirectPlayable = true;
                }
            }
            // Only show "Hold OK for Start Over" in the header when no group
            // rows share the screen (or inside an expanded group), so it never
            // contradicts "Hold OK to browse" on grouped rows.
            if (hasDirectPlayable && (!activeVersionGroupKey_.empty() || !hasGroupRow))
                versions.children.front().text += "   \xC2\xB7   Hold OK for Start Over";
        }
        Element viewport;
        viewport.id = "detail-versions-viewport";
        viewport.style.flow = Flow::Column;
        viewport.style.gap = kVersionRowGap;
        viewport.style.padding = Insets{10, kVersionViewportPadY, 10, kVersionViewportPadY};
        viewport.style.decoration = Decoration::Glass;
        viewport.style.background = Rgb{20, 23, 30};
        viewport.style.opacity = 188;
        viewport.style.borderColor = Rgb{255, 255, 255};
        viewport.style.borderAlpha = 32;
        viewport.style.borderWidth = 1;
        viewport.style.radius = 26;
        viewport.style.height = AxisSize{visible * kVersionRowPitch - kVersionRowGap + 2 * kVersionViewportPadY};
        viewport.style.clipChildren = true;
        for (int i = renderStart; i < renderEnd; ++i) {
            const std::string id = stableRowId(i);
            const bool inLogicalWindow = i >= versionStart_ && i < versionStart_ + visible;
            if (picker_.rows()[i].available) {
                if (inLogicalWindow) graph_.landingOrder.push_back(id);
                viewport.children.push_back(picker_.rowElement(i));
                const std::optional<int> up = picker_.nextSelectable(i, -1);
                const std::optional<int> down = picker_.nextSelectable(i, 1);
                graph_.neighbors[id] = Neighbors{
                    up ? stableRowId(*up) : std::string(),
                    down ? stableRowId(*down) : std::string(), {}, {}};
            } else {
                viewport.children.push_back(picker_.rowElement(i));
            }
        }
        versions.children.push_back(std::move(viewport));
    }
    root_.children.push_back(std::move(versions));
    Element statusLabel = label("detail-status", status_, 20, TextRole::Caption);
    statusLabel.style.text.color = theme::textMuted();
    root_.children.push_back(std::move(statusLabel));

    // The action row sits above the list; Down from any action walks the
    // list in the picker's order.
    if (!actionIds.empty()) {
        const std::optional<int> first = picker_.nextSelectable(-1, 1);
        const std::string firstId =
            first ? VersionPicker::rowIdFor(picker_.rows()[*first].id) : std::string();
        for (std::size_t ai = 0; ai < actionIds.size(); ++ai) {
            Neighbors n;
            n.down = firstId;
            if (ai > 0) n.left = actionIds[ai - 1];
            if (ai + 1 < actionIds.size()) n.right = actionIds[ai + 1];
            graph_.neighbors[actionIds[ai]] = std::move(n);
        }
        if (first) {
            Neighbors& row = graph_.neighbors[VersionPicker::rowIdFor(picker_.rows()[*first].id)];
            row.up = actionIds.front();
        }
    }

    // Mark rows inside the logical window usable even while an animated scroll
    // puts their un-offset layout rect just past the viewport clip edge.
    solveLayout(root_, LayoutConstraints{1920, 1080});
    if (!picker_.rows().empty()) {
        int room = 1080 - kTopPadding - 46 - 76;
        for (const auto& child : root_.children) {
            if (child.id == "detail-versions" || child.id == "detail-status") continue;
            room -= child.style.height.px.value_or(0) + kSectionGap;
        }
        const int count = int(picker_.rows().size());
        const int visible = std::max(1, std::min({5, count, room / kVersionRowPitch}));
        const int end = std::min(count, versionStart_ + visible);
        for (int i = versionStart_; i < end; ++i) {
            if (!picker_.rows()[i].available) continue;
            if (Element* row = findElement(root_, VersionPicker::rowIdFor(picker_.rows()[i].id)))
                row->visible = true;
        }
    }
    focus_.restore(root_, graph_, focusId);
    updateVersionLabels(root_, focus_.focusedId());
}

namespace {

constexpr int kSeriesTopPadding = 136;
constexpr int kEpisodeCardWidth = 414;
constexpr int kEpisodeCardHeight = 233;
constexpr int kEpisodeCardGap = 28;
constexpr int kEpisodeVisibleSlots = 4;
constexpr int kEpisodePadX = 12;
constexpr int kSeasonPillHeight = 46;
constexpr int kSeasonPillGap = 12;
constexpr int kMaxVisibleSeasons = 8;

std::string seasonTabId(int seasonNumber) {
    return "detail-season:" + std::to_string(seasonNumber);
}

std::string episodeCardId(std::string_view epId) {
    return "detail-ep:" + std::string(epId);
}

std::string episodeMetaLine(const DetailEpisodeCard& ep, bool includeNumbers) {
    std::string meta;
    if (includeNumbers) {
        if (ep.seasonNumber > 0) meta += "S" + std::to_string(ep.seasonNumber) + " \xC2\xB7 ";
        if (ep.episodeNumber > 0) meta += "E" + std::to_string(ep.episodeNumber);
    }
    if (ep.runtimeMinutes > 0) {
        if (!meta.empty()) meta += " \xC2\xB7 ";
        const int hours = ep.runtimeMinutes / 60;
        const int minutes = ep.runtimeMinutes % 60;
        if (hours) meta += std::to_string(hours) + "h";
        if (hours && minutes) meta += " ";
        if (minutes) meta += std::to_string(minutes) + "m";
    }
    if (ep.played) {
        if (!meta.empty()) meta += " \xC2\xB7 ";
        meta += "Watched";
    } else if (ep.inProgress && !ep.resumeLabel.empty()) {
        if (!meta.empty()) meta += " \xC2\xB7 ";
        meta += ep.resumeLabel;
    }
    return meta;
}

std::string episodeSpotlightTitle(const DetailEpisodeCard& ep) {
    std::string head;
    if (ep.seasonNumber > 0) head += "S" + std::to_string(ep.seasonNumber) + " \xC2\xB7 ";
    if (ep.episodeNumber > 0) head += "E" + std::to_string(ep.episodeNumber);
    if (!ep.title.empty()) {
        if (!head.empty()) head += "   \xE2\x80\x94   ";
        head += ep.title;
    }
    const std::string meta = episodeMetaLine(ep, false);
    if (!meta.empty()) {
        if (!head.empty()) head += "   \xC2\xB7   ";
        head += meta;
    }
    return head;
}

int estimatePillWidth(std::string_view text) {
    const int chars = static_cast<int>(text.size());
    return std::clamp(chars * 12 + 44, 118, 220);
}

} // namespace

void DetailScreen::buildSeriesView(std::string_view focusId) {
    picker_ = VersionPicker(std::vector<VersionRow>{});
    graph_ = FocusGraph{};

    root_ = Element{};
    root_.id = "detail-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kSeriesTopPadding, 0, 0};
    root_.style.gap = 0;
    root_.style.decoration = Decoration::Hero;
    root_.style.artwork = model_.backdropUrl;
    root_.text = model_.title;
    root_.style.text.hidden = true;

    auto addSpacer = [](Element& parent, std::string id, int height) {
        Element s;
        s.id = std::move(id);
        s.style.height = AxisSize{height};
        parent.children.push_back(std::move(s));
    };

    // --- Hero header (title or transparent logo, meta line, concise series overview) ---
    const bool hasSeriesLogo = !model_.logoUrl.empty();
    Element heading = label("detail-title", model_.title, 62, TextRole::Title, true, 1,
                            hasSeriesLogo ? 92 : 76);
    heading.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 62, false, 1);
    heading.style.text.color = theme::kTextPrimary;
    if (hasSeriesLogo) {
        heading.style.decoration = Decoration::Logo;
        heading.style.artwork = model_.logoUrl;
    }
    heading.style.width = AxisSize{1100};
    root_.children.push_back(std::move(heading));
    addSpacer(root_, "detail-gap-meta", 6);

    Element metaRow;
    metaRow.id = "detail-series-meta-row";
    metaRow.style.flow = Flow::Row;
    metaRow.style.gap = 10;
    metaRow.style.height = AxisSize{theme::typeScale(32)};
    int seriesPillsW = 0;
    const std::size_t nRatings = std::min<std::size_t>(model_.ratings.size(), 3);
    for (std::size_t ri = 0; ri < nRatings; ++ri) {
        const RatingChip& rc = model_.ratings[ri];
        Element pill;
        pill.id = "detail-rating-" + std::to_string(ri);
        pill.type = ElementType::Label;
        pill.text = rc.label;
        pill.style.centered = true;
        const int pw = std::max(72, int(rc.label.size()) * 9 + 24);
        pill.style.width = AxisSize{pw};
        pill.style.height = AxisSize{theme::typeScale(28)};
        pill.style.radius = 7;
        pill.style.opacity = 228;
        pill.style.borderWidth = 1;
        pill.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 14);
        if (rc.source == "imdb") {
            pill.style.background = Rgb{46, 38, 18};
            pill.style.borderColor = Rgb{245, 197, 24};
            pill.style.borderAlpha = 130;
            pill.style.text.color = Rgb{252, 216, 78};
        } else if (rc.source == "rt_critic") {
            const bool fresh = rc.score >= 60;
            pill.style.background = fresh ? Rgb{52, 22, 24} : Rgb{38, 42, 34};
            pill.style.borderColor = fresh ? Rgb{242, 78, 78} : Rgb{156, 178, 132};
            pill.style.borderAlpha = 128;
            pill.style.text.color = fresh ? Rgb{255, 152, 146} : Rgb{198, 216, 176};
        } else if (rc.source == "mal" || rc.source == "anilist") {
            pill.style.background = Rgb{20, 34, 56};
            pill.style.borderColor = Rgb{96, 165, 250};
            pill.style.borderAlpha = 128;
            pill.style.text.color = Rgb{164, 212, 255};
        } else if (rc.source == "rt_audience") {
            pill.style.background = Rgb{46, 34, 20};
            pill.style.borderColor = Rgb{251, 191, 36};
            pill.style.borderAlpha = 104;
            pill.style.text.color = Rgb{252, 218, 134};
        } else {
            pill.style.background = Rgb{28, 34, 46};
            pill.style.borderColor = Rgb{148, 163, 184};
            pill.style.borderAlpha = 92;
            pill.style.text.color = Rgb{220, 228, 242};
        }
        metaRow.children.push_back(std::move(pill));
        seriesPillsW += pw + 10;
    }
    Element resLabel = label("detail-resume",
                             model_.resumeLabel.empty() ? std::string("TV Series")
                                                        : model_.resumeLabel,
                             20, TextRole::Caption, false, 1, 28);
    resLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 20);
    resLabel.style.text.color = Rgb{196, 206, 226};
    resLabel.style.width = AxisSize{std::max(240, 1100 - seriesPillsW)};
    metaRow.children.push_back(std::move(resLabel));
    root_.children.push_back(std::move(metaRow));

    if (!model_.overview.empty()) {
        addSpacer(root_, "detail-gap-ov", 10);
        auto summary = label("detail-overview", model_.overview, 20, TextRole::Body, true, 2, 54);
        summary.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 20, true, 2);
        summary.style.width = AxisSize{880};
        summary.style.text.color = Rgb{198, 204, 218};
        root_.children.push_back(std::move(summary));
    }

    // --- Primary CTA bar ("Resume S5 · E14" | "Versions" | "Start Over") ---
    const bool hasPrimary = !model_.primaryEpisodeId.empty();
    std::vector<std::string> seriesActionIds;
    if (hasPrimary) {
        addSpacer(root_, "detail-gap-cta", 20);
        Element actions;
        actions.id = "detail-actions";
        actions.style.flow = Flow::Row;
        actions.style.gap = 16;
        actions.style.height = AxisSize{58};

        Element play;
        play.type = ElementType::Button;
        play.id = std::string(kPlayId);
        play.text = model_.primaryEpisodeLabel.empty() ? std::string(strings::kPlay)
                                                       : model_.primaryEpisodeLabel;
        play.focusable = true;
        play.style.centered = true;
        play.style.decoration = Decoration::Glass;
        play.style.icon = IconKind::Play;
        play.style.iconSize = 20;
        play.style.radius = 29;
        play.style.background = Rgb{255, 255, 255};
        play.style.opacity = 58;
        play.style.borderColor = Rgb{255, 255, 255};
        play.style.borderAlpha = 88;
        play.style.borderWidth = 1;
        play.style.width = AxisSize{std::clamp(static_cast<int>(play.text.size()) * 13 + 96, 200, 360)};
        play.style.height = AxisSize{58};
        play.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
        actions.children.push_back(std::move(play));
        graph_.landingOrder.push_back(std::string(kPlayId));
        seriesActionIds.push_back(std::string(kPlayId));

        Element versionsBtn;
        versionsBtn.type = ElementType::Button;
        versionsBtn.id = std::string(kVersionsId);
        versionsBtn.text = "Versions";
        versionsBtn.focusable = true;
        versionsBtn.style.centered = true;
        versionsBtn.style.decoration = Decoration::Glass;
        versionsBtn.style.icon = IconKind::Versions;
        versionsBtn.style.iconSize = 20;
        versionsBtn.style.radius = 29;
        versionsBtn.style.background = Rgb{255, 255, 255};
        versionsBtn.style.opacity = 32;
        versionsBtn.style.borderColor = Rgb{255, 255, 255};
        versionsBtn.style.borderAlpha = 46;
        versionsBtn.style.borderWidth = 1;
        versionsBtn.style.width = AxisSize{192};
        versionsBtn.style.height = AxisSize{58};
        versionsBtn.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 21);
        actions.children.push_back(std::move(versionsBtn));
        graph_.landingOrder.push_back(std::string(kVersionsId));
        seriesActionIds.push_back(std::string(kVersionsId));

        if (model_.primaryEpisodeInProgress) {
            Element startOver;
            startOver.type = ElementType::Button;
            startOver.id = std::string(kStartOverId);
            startOver.text = std::string(strings::kStartOver);
            startOver.focusable = true;
            startOver.style.centered = true;
            startOver.style.decoration = Decoration::Glass;
            startOver.style.icon = IconKind::Restart;
            startOver.style.iconSize = 20;
            startOver.style.radius = 29;
            startOver.style.background = Rgb{255, 255, 255};
            startOver.style.opacity = 32;
            startOver.style.borderColor = Rgb{255, 255, 255};
            startOver.style.borderAlpha = 46;
            startOver.style.borderWidth = 1;
            startOver.style.width = AxisSize{210};
            startOver.style.height = AxisSize{58};
            startOver.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 21);
            actions.children.push_back(std::move(startOver));
            graph_.landingOrder.push_back(std::string(kStartOverId));
            seriesActionIds.push_back(std::string(kStartOverId));
        }

        root_.children.push_back(std::move(actions));
    }

    // --- Horizontal Season Selector Pill Bar ---
    addSpacer(root_, "detail-gap-seasons", 28);
    std::string activeSeasonPillId;
    int selectedSeasonIdx = 0;
    const int seasonCount = static_cast<int>(model_.seasons.size());
    if (seasonCount > 0) {
        for (int i = 0; i < seasonCount; ++i) {
            if (model_.seasons[i].seasonNumber == model_.selectedSeasonNumber) {
                selectedSeasonIdx = i;
                break;
            }
        }
        int seasonFocusIdx = selectedSeasonIdx;
        for (int i = 0; i < seasonCount; ++i) {
            if (seasonTabId(model_.seasons[i].seasonNumber) == focusId) {
                seasonFocusIdx = i;
                break;
            }
        }
        seasonOffset_ = std::clamp(seasonOffset_,
                                   std::max(0, seasonFocusIdx - kMaxVisibleSeasons + 1),
                                   seasonFocusIdx);
        seasonOffset_ = std::min(seasonOffset_, std::max(0, seasonCount - kMaxVisibleSeasons));
        const int seasonEnd = std::min(seasonCount, seasonOffset_ + kMaxVisibleSeasons);

        Element seasonBar;
        seasonBar.id = "detail-seasons-bar";
        seasonBar.style.flow = Flow::Row;
        seasonBar.style.gap = kSeasonPillGap;
        seasonBar.style.height = AxisSize{kSeasonPillHeight};
        seasonBar.style.width = AxisSize{1920 - kSafeX * 2};

        for (int i = seasonOffset_; i < seasonEnd; ++i) {
            const DetailSeasonTab& tab = model_.seasons[i];
            const std::string id = seasonTabId(tab.seasonNumber);
            const bool active = tab.seasonNumber == model_.selectedSeasonNumber;
            if (active) activeSeasonPillId = id;

            Element pill;
            pill.type = ElementType::Button;
            pill.id = id;
            pill.text = tab.label;
            pill.focusable = true;
            pill.style.centered = true;
            pill.style.decoration = Decoration::Glass;
            pill.style.radius = kSeasonPillHeight / 2;
            pill.style.height = AxisSize{kSeasonPillHeight};
            pill.style.width = AxisSize{estimatePillWidth(tab.label)};
            pill.style.text = theme::weightedStyle(TextRole::Control,
                                                   active ? FontWeight::Bold : FontWeight::Medium,
                                                   20);
            if (active) {
                pill.style.background = Rgb{255, 255, 255};
                pill.style.opacity = 52;
                pill.style.borderColor = Rgb{255, 255, 255};
                pill.style.borderAlpha = 96;
                pill.style.borderWidth = 1;
                pill.style.text.color = theme::kTextPrimary;
            } else {
                pill.style.background = Rgb{24, 28, 38};
                pill.style.opacity = 185;
                pill.style.borderColor = Rgb{255, 255, 255};
                pill.style.borderAlpha = 28;
                pill.style.borderWidth = 1;
                pill.style.text.color = Rgb{196, 204, 220};
            }
            seasonBar.children.push_back(std::move(pill));
        }
        root_.children.push_back(std::move(seasonBar));

        // Neighbor links across ALL seasons so Left/Right can scroll the window.
        for (int i = 0; i < seasonCount; ++i) {
            const std::string id = seasonTabId(model_.seasons[i].seasonNumber);
            graph_.landingOrder.push_back(id);
            Neighbors n;
            n.up = hasPrimary ? std::string(kPlayId) : std::string();
            if (i > 0) n.left = seasonTabId(model_.seasons[i - 1].seasonNumber);
            if (i + 1 < seasonCount) n.right = seasonTabId(model_.seasons[i + 1].seasonNumber);
            graph_.neighbors[id] = std::move(n);
        }
    } else if (model_.seasonsLoading) {
        Element loading = label("detail-seasons-loading", "Loading seasons\xE2\x80\xA6", 20,
                                TextRole::Caption, false, 1, kSeasonPillHeight);
        loading.style.text.color = Rgb{180, 188, 206};
        root_.children.push_back(std::move(loading));
    } else {
        Element empty = label("detail-seasons-empty", "No seasons available yet", 20,
                              TextRole::Caption, false, 1, kSeasonPillHeight);
        empty.style.text.color = Rgb{166, 174, 190};
        root_.children.push_back(std::move(empty));
    }

    // --- Section header ("Season 1 · 23 episodes" + right-aligned window range) ---
    addSpacer(root_, "detail-gap-ep-head", 24);
    const int epCount = static_cast<int>(model_.episodes.size());
    std::string headerText = model_.sectionTitle.empty() ? "Episodes" : model_.sectionTitle;
    if (seasonCount > 0 && selectedSeasonIdx >= 0 && selectedSeasonIdx < seasonCount) {
        const DetailSeasonTab& sel = model_.seasons[selectedSeasonIdx];
        headerText = sel.label;
        const int shownCount = epCount > 0 ? epCount : sel.episodeCount;
        if (shownCount > 0) {
            headerText += "  \xC2\xB7  " + std::to_string(shownCount) +
                          (shownCount == 1 ? " episode" : " episodes");
        }
        if (epCount > 0) headerText += "   \xC2\xB7   Hold OK for versions";
    }

    int epFocusIdx = -1;
    for (int i = 0; i < epCount; ++i) {
        if (episodeCardId(model_.episodes[i].id) == focusId) {
            epFocusIdx = i;
            break;
        }
    }
    if (epFocusIdx < 0) {
        // Default window to start on the primary episode if it lives in this season.
        episodeOffset_ = 0;
        if (!model_.primaryEpisodeId.empty()) {
            for (int i = 0; i < epCount; ++i) {
                if (model_.episodes[i].id == model_.primaryEpisodeId) {
                    episodeOffset_ = std::max(0, std::min(i, epCount - kEpisodeVisibleSlots));
                    break;
                }
            }
        }
    } else {
        const int visibleSpan = kEpisodeVisibleSlots;
        episodeOffset_ = std::clamp(episodeOffset_,
                                    std::max(0, epFocusIdx - visibleSpan + 1),
                                    epFocusIdx);
        episodeOffset_ = std::min(episodeOffset_, std::max(0, epCount - kEpisodeVisibleSlots));
    }
    const int epEnd = std::min(epCount, episodeOffset_ + kEpisodeVisibleSlots);

    Element epHeaderRow;
    epHeaderRow.id = "detail-episodes-header";
    epHeaderRow.style.flow = Flow::Row;
    epHeaderRow.style.height = AxisSize{34};
    epHeaderRow.style.width = AxisSize{4 * kEpisodeCardWidth + 3 * kEpisodeCardGap};

    Element epTitle = label("detail-versions-title", headerText, 24, TextRole::Heading, false, 1, 34);
    epTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 24);
    epTitle.style.text.color = theme::kTextPrimary;
    epTitle.style.width = AxisSize{1200};
    epHeaderRow.children.push_back(std::move(epTitle));

    if (epCount > 4) {
        const int rangeEnd = std::min(epCount, episodeOffset_ + 4);
        std::string rangeText = std::to_string(episodeOffset_ + 1) + "\xE2\x80\x93" +
                                std::to_string(rangeEnd) + " of " + std::to_string(epCount);
        Element counter = label("detail-episodes-counter", std::move(rangeText), 18,
                                TextRole::Caption, false, 1, 34);
        counter.style.alignRight = true;
        counter.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 18);
        counter.style.text.color = Rgb{214, 222, 236};
        epHeaderRow.children.push_back(std::move(counter));
    }
    root_.children.push_back(std::move(epHeaderRow));
    addSpacer(root_, "detail-gap-shelf", 16);

    // --- Horizontal 16:9 Episode Card Shelf ---
    const int shelfHeight = kEpisodeCardHeight + 10 + 28 + 4 + 24;
    if (epCount > 0) {
        Element shelf;
        shelf.id = "detail-episodes-shelf";
        shelf.style.flow = Flow::Row;
        shelf.style.gap = kEpisodeCardGap;
        shelf.style.height = AxisSize{shelfHeight};
        const int visibleCards = epEnd - episodeOffset_;
        shelf.style.width = AxisSize{visibleCards * kEpisodeCardWidth +
                                     std::max(0, visibleCards - 1) * kEpisodeCardGap};

        for (int i = episodeOffset_; i < epEnd; ++i) {
            const DetailEpisodeCard& ep = model_.episodes[i];
            const std::string cid = episodeCardId(ep.id);

            Element card;
            card.type = ElementType::Button;
            card.id = cid;
            card.text = ep.title;
            card.focusable = true;
            card.style.width = AxisSize{kEpisodeCardWidth};
            card.style.height = AxisSize{kEpisodeCardHeight};
            card.style.flow = Flow::Column;
            card.style.padding = Insets{kEpisodePadX, 0, kEpisodePadX, 12};
            card.style.gap = 0;
            card.style.radius = 14;
            card.style.background = theme::surfaceRaised();
            card.style.decoration = Decoration::Cover;
            card.style.artwork = ep.artworkUrl;
            card.style.text = theme::roleStyle(TextRole::Caption, 18);
            card.style.text.hidden = true;

            // Top-left episode pill badge (or WATCHED badge).
            const std::string badgeText =
                ep.played ? std::string("WATCHED")
                          : (ep.episodeNumber > 0 ? ("E" + std::to_string(ep.episodeNumber))
                                                  : std::string());
            if (!badgeText.empty()) {
                Element badgeWrap;
                badgeWrap.id = cid + "-badge-wrap";
                badgeWrap.style.padding = Insets{0, 12, 0, 0};
                badgeWrap.style.height = AxisSize{34};
                Element badge = label(cid + "-badge", badgeText, 13, TextRole::Caption, false, 1, 24);
                badge.style.centered = true;
                badge.style.width = AxisSize{ep.played ? 92 : std::max(44, int(badgeText.size()) * 10 + 18)};
                badge.style.radius = 6;
                badge.style.background = ep.played ? Rgb{28, 74, 48} : Rgb{14, 16, 22};
                badge.style.opacity = 220;
                badge.style.borderColor = Rgb{255, 255, 255};
                badge.style.borderAlpha = ep.played ? 72 : 46;
                badge.style.borderWidth = 1;
                badge.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 13);
                badge.style.text.color = ep.played ? Rgb{202, 246, 218} : Rgb{242, 245, 252};
                badgeWrap.children.push_back(std::move(badge));
                card.children.push_back(std::move(badgeWrap));
            }

            if (ep.inProgress && ep.progressFraction && *ep.progressFraction > 0.0f) {
                Element spacer;
                spacer.id = cid + "-spacer";
                card.children.push_back(std::move(spacer));
                const float fraction = std::clamp(*ep.progressFraction, 0.0f, 1.0f);
                const int usable = std::max(0, kEpisodeCardWidth - 2 * kEpisodePadX);
                Element track;
                track.id = cid + "-progress-track";
                track.style.width = AxisSize{usable};
                track.style.height = AxisSize{theme::kHomeProgressHeight};
                track.style.radius = theme::kHomeProgressHeight / 2;
                track.style.background = Rgb{255, 255, 255};
                track.style.opacity = 78;
                track.style.flow = Flow::Row;
                Element bar;
                bar.id = cid + "-progress";
                bar.style.width = AxisSize{std::max(6, static_cast<int>(std::lround(fraction * usable)))};
                bar.style.height = AxisSize{theme::kHomeProgressHeight};
                bar.style.radius = theme::kHomeProgressHeight / 2;
                bar.style.background = theme::progress();
                track.children.push_back(std::move(bar));
                card.children.push_back(std::move(track));
            }

            Element col;
            col.id = cid + "-col";
            col.style.flow = Flow::Column;
            col.style.width = AxisSize{kEpisodeCardWidth};
            col.style.height = AxisSize{shelfHeight};
            col.style.gap = 0;
            col.children.push_back(std::move(card));
            addSpacer(col, cid + "-tgap", 10);

            std::string cardTitle = ep.title.empty()
                                        ? ("Episode " + std::to_string(ep.episodeNumber))
                                        : ep.title;
            Element titleLabel = label(cid + "-title", std::move(cardTitle), 21,
                                       TextRole::Body, false, 1, 28);
            titleLabel.style.text = theme::weightedStyle(TextRole::Body, FontWeight::SemiBold, 21);
            titleLabel.style.text.color = theme::kTextPrimary;
            col.children.push_back(std::move(titleLabel));
            addSpacer(col, cid + "-mgap", 4);

            std::string meta = episodeMetaLine(ep, true);
            Element metaLabel = label(cid + "-meta", std::move(meta), 17,
                                      TextRole::Caption, false, 1, 24);
            metaLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Medium, 17);
            metaLabel.style.text.color = Rgb{166, 174, 190};
            col.children.push_back(std::move(metaLabel));

            shelf.children.push_back(std::move(col));
        }
        root_.children.push_back(std::move(shelf));

        // Neighbor links across ALL episodes so Left/Right slides smoothly.
        // On single-season shows, Up from episodes returns directly to Play
        // (skipping the redundant single-season pill); on multi-season shows,
        // Up lands on the active season pill so Left/Right switches seasons.
        const bool showSeasonNav = seasonCount > 1 && !activeSeasonPillId.empty();
        const std::string upTarget =
            showSeasonNav ? activeSeasonPillId
                          : (hasPrimary ? std::string(kPlayId)
                                        : (!activeSeasonPillId.empty() ? activeSeasonPillId
                                                                       : std::string()));
        for (int i = 0; i < epCount; ++i) {
            const std::string cid = episodeCardId(model_.episodes[i].id);
            graph_.landingOrder.push_back(cid);
            Neighbors n;
            n.up = upTarget;
            if (i > 0) n.left = episodeCardId(model_.episodes[i - 1].id);
            if (i + 1 < epCount) n.right = episodeCardId(model_.episodes[i + 1].id);
            graph_.neighbors[cid] = std::move(n);
        }
    } else {
        Element placeholder;
        placeholder.id = "detail-episodes-empty-box";
        placeholder.style.width = AxisSize{kEpisodeCardWidth * 2};
        placeholder.style.height = AxisSize{110};
        placeholder.style.padding = Insets{28, 28, 28, 28};
        placeholder.style.radius = 16;
        placeholder.style.background = Rgb{22, 26, 36};
        placeholder.style.opacity = 195;
        placeholder.style.borderColor = Rgb{255, 255, 255};
        placeholder.style.borderAlpha = 26;
        placeholder.style.borderWidth = 1;
        Element msg = label("detail-episodes-empty",
                            model_.episodesLoading ? "Loading episodes\xE2\x80\xA6"
                                                   : "No episodes available for this season",
                            21, TextRole::Body, false, 1, 52);
        msg.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 21);
        msg.style.text.color = Rgb{182, 190, 208};
        placeholder.children.push_back(std::move(msg));
        root_.children.push_back(std::move(placeholder));
        addSpacer(root_, "detail-gap-empty-fill", shelfHeight - 110);
    }

    // Wire vertical & horizontal links for the series action bar and season pills.
    const std::string firstVisibleEpId =
        epCount > 0 ? episodeCardId(model_.episodes[std::clamp(epFocusIdx >= 0 ? epFocusIdx : episodeOffset_, 0, epCount - 1)].id)
                    : std::string();
    const std::string actionDownTarget =
        (seasonCount > 1 && !activeSeasonPillId.empty())
            ? activeSeasonPillId
            : (!firstVisibleEpId.empty() ? firstVisibleEpId : activeSeasonPillId);
    for (std::size_t ai = 0; ai < seriesActionIds.size(); ++ai) {
        Neighbors n;
        n.down = actionDownTarget;
        if (ai > 0) n.left = seriesActionIds[ai - 1];
        if (ai + 1 < seriesActionIds.size()) n.right = seriesActionIds[ai + 1];
        graph_.neighbors[seriesActionIds[ai]] = std::move(n);
    }
    for (int i = 0; i < seasonCount; ++i) {
        const std::string sid = seasonTabId(model_.seasons[i].seasonNumber);
        graph_.neighbors[sid].down = firstVisibleEpId;
    }

    // --- Focused Episode Spotlight Strip ---
    addSpacer(root_, "detail-gap-spotlight", 22);
    Element spotTitle = label("detail-ep-spotlight-title", {}, 21, TextRole::Heading, false, 1, 28);
    spotTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::SemiBold, 21);
    spotTitle.style.text.color = Rgb{236, 240, 248};
    spotTitle.style.width = AxisSize{1100};
    root_.children.push_back(std::move(spotTitle));
    addSpacer(root_, "detail-gap-spot-ov", 4);
    Element spotOv = label("detail-ep-spotlight-overview", {}, 19, TextRole::Body, true, 2, 50);
    spotOv.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 19, true, 2);
    spotOv.style.text.color = Rgb{188, 196, 214};
    spotOv.style.width = AxisSize{980};
    root_.children.push_back(std::move(spotOv));

    addSpacer(root_, "detail-gap-status", 12);
    Element statusLabel = label("detail-status", status_, 18, TextRole::Caption, false, 1, 24);
    statusLabel.style.text.color = theme::textMuted();
    root_.children.push_back(std::move(statusLabel));

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, focusId);
    updateEpisodeSpotlight();
}

void DetailScreen::updateEpisodeSpotlight() {
    if (!model_.isSeriesView) return;
    const DetailEpisodeCard* ep = episodeForRow(focus_.focusedId());
    if (!ep && !model_.primaryEpisodeId.empty()) ep = episodeForRow(episodeCardId(model_.primaryEpisodeId));
    if (!ep && !model_.episodes.empty()) ep = &model_.episodes.front();
    if (Element* titleEl = findElement(root_, "detail-ep-spotlight-title")) {
        titleEl->text = ep ? episodeSpotlightTitle(*ep) : std::string();
    }
    if (Element* ovEl = findElement(root_, "detail-ep-spotlight-overview")) {
        ovEl->text = ep ? ep->overview : std::string();
    }
}

const DetailEpisodeCard* DetailScreen::episodeForRow(std::string_view rowId) const {
    constexpr std::string_view kPrefix = "detail-ep:";
    if (rowId.rfind(kPrefix, 0) != 0) return nullptr;
    const std::string_view epId = rowId.substr(kPrefix.size());
    for (const DetailEpisodeCard& ep : model_.episodes)
        if (ep.id == epId) return &ep;
    return nullptr;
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
            if (model_.isSeriesView) {
                if (id == kPlayId && !model_.primaryEpisodeId.empty()) {
                    return {Result::Kind::Play, model_.primaryEpisodeId};
                }
                if (id == kVersionsId && !model_.primaryEpisodeId.empty()) {
                    return {Result::Kind::OpenVersions, model_.primaryEpisodeId};
                }
                if (id == kStartOverId && !model_.primaryEpisodeId.empty()) {
                    Result res{Result::Kind::StartOver, model_.primaryEpisodeId};
                    res.intent = media::PlayIntent::StartOver;
                    res.checkpointNs = 0;
                    return res;
                }
                if (id.rfind("detail-season:", 0) == 0) {
                    const int seasonNum = std::atoi(id.substr(14).c_str());
                    if (seasonNum != model_.selectedSeasonNumber) {
                        Result res;
                        res.kind = Result::Kind::SelectSeason;
                        res.seasonNumber = seasonNum;
                        return res;
                    }
                    // Already selected: Enter jumps straight down to the first episode.
                    if (!model_.episodes.empty()) {
                        const std::string firstEp = episodeCardId(model_.episodes.front().id);
                        buildSeriesView(firstEp);
                        animator_.retarget(focus_.focusedId(), now);
                    }
                    return {};
                }
                if (const DetailEpisodeCard* ep = episodeForRow(id)) {
                    return {Result::Kind::Play, ep->id};
                }
                return {};
            }
            const std::optional<std::int64_t> checkpoint = checkpointPosition();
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
            if (id == kAllEpisodesId && !model_.seriesId.empty()) {
                Result result;
                result.kind = Result::Kind::OpenSeries;
                result.seriesId = model_.seriesId;
                result.seasonNumber =
                    model_.episodeSeasonNumber > 0 ? model_.episodeSeasonNumber : -1;
                return result;
            }
            if (const std::optional<std::string> selected = picker_.selectedIdForRow(id);
                selected.has_value()) {
                if (const DisplayVersionGroup* group = versionGroupForRow(*selected);
                    group != nullptr && !group->memberIndices.empty()) {
                    const std::string& bestId = model_.versions[group->memberIndices.front()].row.id;
                    Result result{Result::Kind::Play, bestId};
                    if (checkpoint && bestId == model_.preferredVersionId) {
                        result.intent = media::PlayIntent::ResumeExact;
                        result.checkpointNs = *checkpoint;
                    } else if (const std::optional<std::int64_t> resumePos =
                                   versionResumePosition()) {
                        result.intent = media::PlayIntent::StartAtChapter;
                        result.checkpointNs = *resumePos;
                    }
                    return result;
                }
                if (versionFor(*selected) != nullptr) {
                    Result result{Result::Kind::Play, *selected};
                    if (checkpoint && *selected == model_.preferredVersionId) {
                        result.intent = media::PlayIntent::ResumeExact;
                        result.checkpointNs = *checkpoint;
                    } else if (isPlayableVersionId(*selected)) {
                        if (const std::optional<std::int64_t> resumePos =
                                versionResumePosition()) {
                            // Alternate versions resume from the saved timestamp via
                            // StartAtChapter instead of enforcing the old release's pin.
                            result.intent = media::PlayIntent::StartAtChapter;
                            result.checkpointNs = *resumePos;
                        }
                    }
                    return result;
                }
            }
            return {};
        }
        case RemoteKey::LongPress: {
            if (model_.isSeriesView) {
                const std::string& id = focus_.focusedId();
                if (const DetailEpisodeCard* ep = episodeForRow(id)) {
                    return {Result::Kind::OpenVersions, ep->id};
                }
                if (id == kPlayId && !model_.primaryEpisodeId.empty()) {
                    return {Result::Kind::OpenVersions, model_.primaryEpisodeId};
                }
                return {};
            }
            const std::string& id = focus_.focusedId();
            const std::optional<std::string> selected = picker_.selectedIdForRow(id);
            if (!selected) return {};
            // Long-press on a category group drills in to show every option inside it.
            if (const DisplayVersionGroup* group = versionGroupForRow(*selected);
                group != nullptr && group->memberIndices.size() >= 2) {
                activeVersionGroupKey_ = group->key;
                versionStart_ = 0;
                const std::string firstMemberRow =
                    VersionPicker::rowIdFor(model_.versions[group->memberIndices.front()].row.id);
                build(firstMemberRow, false, now);
                animator_.retarget(focus_.focusedId(), now);
                return {};
            }
            if (!isPlayableVersionId(*selected)) return {};
            const DetailVersion* ver = versionFor(*selected);
            if (!ver) return {};
            const std::optional<std::int64_t> resumePos = versionResumePosition();
            if (!resumePos) return {};
            const std::optional<std::int64_t> checkpoint = checkpointPosition();
            Result result;
            result.kind = Result::Kind::VersionOptions;
            result.versionId = *selected;
            result.versionLabel = ver->row.label;
            result.intent = (checkpoint && *selected == model_.preferredVersionId)
                                ? media::PlayIntent::ResumeExact
                                : media::PlayIntent::StartAtChapter;
            result.checkpointNs = *resumePos;
            return result;
        }
        case RemoteKey::Back:
            if (!model_.isSeriesView && !activeVersionGroupKey_.empty()) {
                const std::string returnRow =
                    VersionPicker::rowIdFor(std::string(kGroupIdPrefix) + activeVersionGroupKey_);
                activeVersionGroupKey_.clear();
                versionStart_ = 0;
                build(returnRow, false, now);
                animator_.retarget(focus_.focusedId(), now);
                return {};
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
            if (link != graph_.neighbors.end()) {
                const auto target = direction == Direction::Up      ? link->second.up
                                    : direction == Direction::Down  ? link->second.down
                                    : direction == Direction::Left  ? link->second.left
                                                                    : link->second.right;
                if (!target.empty() && !findElement(root_, target)) {
                    const int oldEpOffset = episodeOffset_;
                    build(target, !model_.isSeriesView, now);
                    if (model_.isSeriesView && !theme::reducedMotion() &&
                        episodeOffset_ != oldEpOffset) {
                        float curX = 0.0f;
                        if (episodeGlideActive_) {
                            const float el = std::chrono::duration<float, std::milli>(
                                                 now - episodeGlideStart_)
                                                 .count();
                            if (el < 200.0f) {
                                const float u = 1.0f - std::clamp(el / 200.0f, 0.0f, 1.0f);
                                curX = episodeGlideFromX_ * (u * u * u * u * u);
                            }
                        }
                        const float pitch = float(kEpisodeCardWidth + kEpisodeCardGap);
                        episodeGlideFromX_ = std::clamp(
                            curX + float(episodeOffset_ - oldEpOffset) * pitch,
                            -pitch * 3.0f, pitch * 3.0f);
                        episodeGlideStart_ = now;
                        episodeGlideActive_ = true;
                    }
                    animator_.retarget(focus_.focusedId(), now);
                    if (model_.isSeriesView &&
                        focus_.focusedId().rfind("detail-season:", 0) == 0) {
                        const int seasonNum =
                            std::atoi(focus_.focusedId().substr(14).c_str());
                        if (seasonNum != model_.selectedSeasonNumber) {
                            Result res;
                            res.kind = Result::Kind::SelectSeason;
                            res.seasonNumber = seasonNum;
                            return res;
                        }
                    }
                    return {};
                }
            }
            if (!focus_.move(root_, graph_, direction)) return {};
            animator_.retarget(focus_.focusedId(), now);
            if (!model_.isSeriesView) updateVersionLabels(root_, focus_.focusedId());
            if (!model_.isSeriesView &&
                focus_.focusedId().rfind(VersionPicker::kRowPrefix, 0) == 0) {
                const int count = int(picker_.rows().size());
                int idx = -1;
                for (int i = 0; i < count; ++i) {
                    if (VersionPicker::rowIdFor(picker_.rows()[i].id) == focus_.focusedId()) {
                        idx = i;
                        break;
                    }
                }
                const int room = [&] {
                    int r = 1080 - kTopPadding - 46 - 76;
                    for (const auto& child : root_.children) {
                        if (child.id == "detail-versions" || child.id == "detail-status") continue;
                        r -= child.style.height.px.value_or(0) + kSectionGap;
                    }
                    return r;
                }();
                const int visible = std::max(1, std::min({5, count, room / kVersionRowPitch}));
                if (idx >= 0 && (idx < versionStart_ || idx >= versionStart_ + visible)) {
                    build(focus_.focusedId(), true, now);
                    animator_.retarget(focus_.focusedId(), now);
                }
            }
            if (model_.isSeriesView) {
                updateEpisodeSpotlight();
                if (focus_.focusedId().rfind("detail-season:", 0) == 0) {
                    const int seasonNum =
                        std::atoi(focus_.focusedId().substr(14).c_str());
                    if (seasonNum != model_.selectedSeasonNumber) {
                        Result res;
                        res.kind = Result::Kind::SelectSeason;
                        res.seasonNumber = seasonNum;
                        return res;
                    }
                }
            }
            return {};
        }
        default:
            return {};
    }
}

} // namespace ui
