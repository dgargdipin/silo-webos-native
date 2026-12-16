#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "media/player_session.hpp"
#include "media/media_source.hpp" // IdentityStrength
#include "player/artifact_hash.hpp"
#include "player/playback_core.hpp"
#include "player/pipeline_adapter.hpp"

namespace platform {

// One wall-clock measurement group (loop, render, swap, demux, feed). A group
// with no samples is published as null, never as zero.
struct TimingSummary {
    uint64_t samples = 0;
    int64_t totalNs = 0;
    int64_t maxNs = 0;
    void add(int64_t ns) {
        ++samples;
        totalNs += ns;
        if (ns > maxNs) maxNs = ns;
    }
};

// One attempt's cushion hold evidence. Every field is optional: anything the
// attempt did not observe publishes null, never a default or a guessed
// percentage.
struct PlaybackHoldDiagnostics {
    std::optional<player::HoldReason> reason;
    std::optional<int64_t> sinceMs;
    std::optional<uint64_t> count;
    // Bytes currently queued in each lane, as the packet queues report them.
    std::optional<uint64_t> bufferedVideoBytes;
    std::optional<uint64_t> bufferedAudioBytes;
    // Container video bitrate, in bits per second, only when actually parsed.
    // bufferedSeconds is derived from it and the queued video bytes; with no
    // parsed bitrate (nobody parses one today) it stays null.
    std::optional<double> videoBitrateBitsPerSecond;
    std::optional<uint64_t> underruns;
};

// Projects a core snapshot's hold/cushion facts onto the evidence shape; a
// parsed container bitrate is passed only when one actually exists.
PlaybackHoldDiagnostics playbackHoldFromCore(const player::CoreSnapshot& snapshot, int64_t nowNs,
                                            std::optional<double> videoBitrateBitsPerSecond =
                                                std::nullopt);

// The same projection from the session snapshot main.cpp owns, so the TV
// adapter publishes the typed hold state through the existing schema instead
// of leaving the whole hold group null.
PlaybackHoldDiagnostics playbackHoldFromSession(const media::SessionSnapshot& snapshot,
                                                int64_t nowNs,
                                                std::optional<double> videoBitrateBitsPerSecond =
                                                    std::nullopt);

// The player JSON's notice field: the viewer-facing outcome of a playback
// action, as the frame owner currently holds it. `ageMs` is measured from the
// frame the notice was published; an absent notice publishes null.
struct NoticeEvidence {
    std::string kind; // "info" | "success" | "refusal" | "persistent"
    std::string reasonCode;
    std::string operationId;
    uint64_t attempt = 0;
    int64_t ageMs = 0;
    std::vector<std::string> recoveryActions;
};

// Everything /state.player needs that the session and the pipeline do not
// own. Empty strings and negative numbers mean "not measured" and are
// published as null.
struct EvidenceDiagnostics {
    player::RunIdentity run;
    std::string mode;
    // Configured adaptive transport mode ("auto" | "single"). Published in
    // run evidence so a Single override is diagnosable without secrets.
    std::string transportMode;
    int64_t elapsedMs = -1;
    uint64_t snapshotSeq = 0;
    std::optional<bool> exportedReady;
    // Transport-resume evidence: the genuine PLAYING callback count baselined
    // before the resume's Play, and whether that resumed transport is still
    // unobserved. Unset means this attempt never resumed.
    std::optional<uint64_t> resumeCallbackBase;
    std::optional<bool> resumePending;
    // What the attempt's resume identity is worth ("verified"|"uncertain"):
    // unset when the attempt proved nothing, so an unproven resource is never
    // published as a resumable one.
    std::optional<media::IdentityStrength> identityStrength;
    TimingSummary loopMs;
    TimingSummary renderMs;
    TimingSummary swapMs;
    TimingSummary demuxMs;
    TimingSummary feedMs;
    // The attempt's audio switch transaction: the stream the viewer asked for,
    // the one the pipeline is proven to decode, the revision and the refusal
    // reason. Unset means this attempt never asked for a switch.
    std::optional<player::AudioSelectionResult> audioSelection;
    // The attempt's cushion hold facts. Unset means the core did not report
    // them, so the whole hold group publishes nulls.
    std::optional<PlaybackHoldDiagnostics> hold;
    // The playback notice on screen for this attempt, if any.
    std::optional<NoticeEvidence> notice;
};

// The `player` object of /state, schemaVersion 1: run/session/clock/video/
// audio/pipeline/io/timing groups. Every fact the player did not observe is
// null; no field is a guess (an unmeasured timing is not 0 ms, an
// unconfirmed output mode is not false). Adapter counters are gated on the
// adapter having observed this attempt at all (stats.loads > 0): with no
// sample the whole group is null, never a measured-looking zero.
// The video.hdr group publishes six independent observations - sourceMetadata,
// encodedMetadataRetained, declarationSubmitted, declarationAccepted,
// decodingObserved, outputModeConfirmed - each from its own evidence.
std::string playbackEvidenceJson(const media::SessionSnapshot& session,
                                 const player::RoutePlan& route,
                                 const player::PipelineStats& stats,
                                 const EvidenceDiagnostics& diagnostics);

// Replaces the `notice` field of an already-serialized player object so the
// frame publisher can attach the live notice without rebuilding the record.
std::string playbackEvidenceWithNotice(const std::string& playerJson,
                                       const std::optional<NoticeEvidence>& notice);

// Retains one attempt's evidence. While the attempt is live every observation
// replaces the record; once it reached Terminal with its cleanup resolved the
// record is frozen, so a poll after natural end still shows the outcome,
// cleanup result, EOS identity and failure text. Records are keyed on the
// application-allocated attempt id: a higher id replaces a frozen record, a
// lower or equal one never does, so stale evidence cannot answer for a newer
// attempt.
class PlaybackEvidence {
public:
    void observe(const media::SessionSnapshot& snapshot, const player::RoutePlan& route,
                 const player::PipelineStats& stats);
    bool retained() const { return frozen_; }
    const media::SessionSnapshot& snapshot() const { return snapshot_; }
    const player::RoutePlan& route() const { return route_; }
    const player::PipelineStats& stats() const { return stats_; }
    std::string json(const EvidenceDiagnostics& diagnostics) const {
        return playbackEvidenceJson(snapshot_, route_, stats_, diagnostics);
    }

private:
    media::SessionSnapshot snapshot_;
    player::RoutePlan route_;
    player::PipelineStats stats_;
    bool frozen_ = false;
};

} // namespace platform
