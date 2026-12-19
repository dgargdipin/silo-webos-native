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
    std::optional<DetailProbe> probe;
    std::vector<DetailVersion> versions;
    bool versionsLoading = false; // a request placeholder is not an edition
    std::string preferredVersionId; // the version Play opens; empty = none
    // Named obstruction that stops Play: the saved link is gone, or two saved
    // links render identically. Shown instead of a resume position, because a
    // position cannot be carried to a different release.
    std::string linkProblem;
    std::string backdropUrl;
    std::string overview;
};

// The Detail route: title, resume state, the probe's own summary, and the
// saved versions. It owns no playback and performs no I/O; Enter returns the
// exact version id the caller must start.
class DetailScreen {
public:
    static constexpr std::string_view kPlayId = "detail-play";
    static constexpr std::string_view kStartOverId = "detail-start-over";
    static constexpr std::string_view kVersionsId = "detail-versions";
    static constexpr std::string_view kVersionsBackId = "versions-back";

    DetailScreen(DetailModel model, FrameTime now);
    // Rebuilds from a newer snapshot while keeping focus when it still names a
    // usable element (a probe summary or a progress update may arrive while the
    // screen is behind the player).
    void refresh(DetailModel model, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }
    bool versionsOpen() const { return versionsOpen_; }
    void openVersions(FrameTime now);

    struct Result {
        enum class Kind { None, Play, Back, StartOver, OpenVersions, CloseVersions };
        Kind kind = Kind::None;
        std::string versionId; // the exact version to start, set only for Play/StartOver
        media::PlayIntent intent = media::PlayIntent::PlayDefault;
        std::optional<std::int64_t> checkpointNs;
    };
    Result handleKey(RemoteKey key, FrameTime now);
    // The attempt's status line (open failures, stopping), visible on Detail
    // exactly like the list's own line.
    void setStatus(const std::string& text);
    const std::string& status() const { return status_; }

private:
    void build(std::string_view focusId);
    void buildVersions(std::string_view focusId);
    void closeVersions();
    const DetailVersion* versionFor(std::string_view versionId) const;
    std::optional<std::int64_t> checkpointPosition() const;
    bool resumeOfferable() const;
    std::string resumeButtonText() const;

    DetailModel model_;
    VersionPicker picker_;
    std::string status_;
    int versionStart_ = 0;
    bool versionsOpen_ = false;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
