#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "media/play_intent.hpp"
#include "ui/version_picker.hpp"

namespace ui {

// One saved version of the item plus the caller's identity for it. The row is
// what the picker draws; `sourceUri` is never drawn (it may carry credentials).
struct DetailVersion {
    VersionRow row;
    std::string sourceUri;
};

// What the probe reported for the version it opened. Present only when the
// probe actually reported; a fact it could not report stays "unknown".
struct DetailProbe {
    std::string videoCodec; // empty = the probe named no video codec
    int width = 0;
    int height = 0;
    int audioTracks = 0;
    int subtitleTracks = 0;
    bool chaptersKnown = false;
    int chapterCount = 0;
};

// One season pill in the Series show-page selector bar.
struct DetailSeasonTab {
    int seasonNumber = 0;
    std::string label;
    int episodeCount = 0;
};

// One 16:9 episode card in the Series show-page horizontal shelf.
struct DetailEpisodeCard {
    std::string id; // e.g. "ether-episode:<epId>"
    int seasonNumber = 0;
    int episodeNumber = 0;
    std::string title;
    std::string overview;
    std::string artworkUrl;
    int runtimeMinutes = 0;
    bool played = false;
    bool inProgress = false;
    std::optional<float> progressFraction;
    std::string resumeLabel; // e.g. "18m left"
};

// Everything the Detail route shows, all of it from data the app already owns:
// the library (title, resume point) and the saved source model (versions). The
// probe is absent until an attempt reported it, and its lines are then drawn
// verbatim: nothing about the file is inferred from the URI.
struct DetailModel {
    std::string itemId;
    std::string title;
    std::optional<float> progressFraction; // known only when the duration is
    // Display/status line, independent from whether a checkpoint is offerable:
    // a status such as "Ether catalogue" is never a resume position.
    std::string resumeLabel;
    // Typed exact-edition checkpoint (ns), present only when a verified/offerable
    // position belongs to the preferred exact edition.
    std::optional<std::int64_t> checkpointNs;
    // Legacy position field retained for older callers. Zero lets the screen
    // parse a "Resume from HH:MM:SS" label, never arbitrary status text.
    std::int64_t resumePositionNs = 0;
    // Same-profile resumable position for explicit alternate version rows,
    // even when the pinned preferred version is unavailable or differs.
    std::optional<std::int64_t> alternateResumeNs;
    std::optional<DetailProbe> probe;
    std::vector<DetailVersion> versions;
    std::string preferredVersionId; // the version Play opens; empty = none
    // Named obstruction that stops Play: the saved link is gone, or two saved
    // links render identically. Shown instead of a resume position, because a
    // position cannot be carried to a different release.
    std::string linkProblem;
    std::string backdropUrl;
    std::string logoUrl;
    std::string overview;
    std::string metadataLine; // e.g. "2026 · 2h 1m · Horror · R"
    std::vector<RatingChip> ratings;
    std::string sectionTitle; // empty defaults to "Versions"
    // Owning series metadata for episode Detail pages, enabling a direct
    // "All Episodes" jump into the Series show page on the episode's season.
    std::string seriesId;
    int episodeSeasonNumber = 0;
    // Apple TV-style Series show-page mode: horizontal season pill bar +
    // 16:9 widescreen episode shelf + focused-episode spotlight strip.
    bool isSeriesView = false;
    std::vector<DetailSeasonTab> seasons;
    int selectedSeasonNumber = -1;
    bool seasonsLoading = false;
    bool episodesLoading = false;
    std::vector<DetailEpisodeCard> episodes;
    std::string primaryEpisodeId;    // e.g. "ether-episode:<epId>"
    std::string primaryEpisodeLabel; // e.g. "Resume S1 · E4" or "Play S1 · E1"
    bool primaryEpisodeInProgress = false;
};

// The Detail route: title, resume state, the probe's own summary, and the
// saved versions. It owns no playback and performs no I/O; Enter returns the
// exact version id the caller must start.
class DetailScreen {
public:
    static constexpr std::string_view kPlayId = "detail-play";
    static constexpr std::string_view kStartOverId = "detail-start-over";
    static constexpr std::string_view kVersionsId = "detail-versions-btn";
    static constexpr std::string_view kAllEpisodesId = "detail-all-episodes";

    DetailScreen(DetailModel model, FrameTime now);
    // Rebuilds from a newer snapshot while keeping focus when it still names a
    // usable element (a probe summary or a progress update may arrive while the
    // screen is behind the player).
    void refresh(DetailModel model, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const;

    struct Result {
        enum class Kind {
            None,
            Play,
            Back,
            StartOver,
            SelectSeason,
            VersionOptions,
            OpenSeries,
            OpenVersions,
        };
        Kind kind = Kind::None;
        std::string versionId; // the exact version to start, set only for Play/StartOver/VersionOptions
        media::PlayIntent intent = media::PlayIntent::PlayDefault;
        std::optional<std::int64_t> checkpointNs;
        int seasonNumber = -1; // set for SelectSeason and OpenSeries
        std::string versionLabel; // set only for VersionOptions
        std::string seriesId; // set only for OpenSeries
    };
    Result handleKey(RemoteKey key, FrameTime now);
    // The attempt's status line (open failures, stopping), visible on Detail
    // exactly like the list's own line.
    void setStatus(const std::string& text);
    const std::string& status() const { return status_; }

private:
    void build(std::string_view focusId);
    void build(std::string_view focusId, bool animateScroll, FrameTime now);
    float versionTrackY(FrameTime now) const;
    float versionScrollOffsetPx(FrameTime now) const;
    void buildSeriesView(std::string_view focusId);
    void updateEpisodeSpotlight();
    struct DisplayVersionGroup {
        std::string key;
        std::string title;
        int rankScore = 0;
        std::vector<std::size_t> memberIndices; // indices into model_.versions
    };
    void rebuildVersionDisplayRows();
    const DisplayVersionGroup* versionGroupForRow(std::string_view rowId) const;
    const DetailEpisodeCard* episodeForRow(std::string_view rowId) const;
    const DetailVersion* versionFor(std::string_view versionId) const;
    std::optional<std::int64_t> checkpointPosition() const;
    std::optional<std::int64_t> versionResumePosition() const;
    bool resumeOfferable() const;
    std::string resumeButtonText() const;

    DetailModel model_;
    std::vector<DisplayVersionGroup> versionGroups_;
    std::string lastItemId_;
    VersionPicker picker_;
    std::string status_;
    std::string activeVersionGroupKey_;
    int versionStart_ = 0;
    int versionRenderStart_ = 0;
    float versionScrollFrom_ = 0.0f;
    float versionScrollTo_ = 0.0f;
    FrameTime versionScrollStart_{};
    bool versionScrollActive_ = false;
    int seasonOffset_ = 0;
    int episodeOffset_ = 0;
    float episodeGlideFromX_ = 0.0f;
    FrameTime episodeGlideStart_{};
    bool episodeGlideActive_ = false;
    bool initialSeriesFocusDone_ = false;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
