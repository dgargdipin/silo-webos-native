#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "media/media_source.hpp"
#include "player/demuxer.hpp"
#include "player/playback_core.hpp"
#include "player/pipeline_adapter.hpp"

namespace media {

// Where the attempt is. Operations are admitted by phase; completion is only
// ever published from observed evidence (a pipeline callback, a qualified
// landing, a settled EOS), so an operation returning true never means done.
enum class SessionPhase {
    Idle,
    Opening,
    ChoosingAudio,
    Preparing,
    Loading,
    Starting,
    Playing,
    Pausing,
    Paused,
    Seeking,
    Switching,
    Draining,
    Unloading,
    Terminal,
};

// Why the attempt reached Terminal. None until then.
enum class SessionOutcome { None, NaturalEnd, UserStop, Cancelled, Failed };

// Whether the pipeline unload is owed, outstanding or resolved. Kept separate
// from the playback outcome: a teardown failure never rewrites a natural end
// or a playback failure.
enum class CleanupResult { NotRequired, Pending, Succeeded, Failed };

// Legacy single-value projection of phase/outcome for the current production
// caller (src/main.cpp). The authoritative state is `phase` + `outcome`.
enum class SessionState { Idle, Ready, Playing, Paused, Stopped, Failed };

struct SessionSnapshot {
    SessionPhase phase = SessionPhase::Idle;
    SessionOutcome outcome = SessionOutcome::None;
    CleanupResult cleanup = CleanupResult::NotRequired;
    std::string cleanupError;
    // Legacy projection, see SessionState above.
    SessionState state = SessionState::Idle;
    std::string error;
    // Attempt identity: increments once per open(); the evidence record uses
    // it to tell a retained terminal attempt from a newer one.
    uint64_t attempt = 0;
    uint64_t segment = 0;
    int videoStream = -1;
    int audioStream = -1;
    // Route decision the session stopped at. AudioChoiceRequired means the
    // file was opened but nothing is playing: the viewer picks a candidate.
    player::RouteDisposition disposition = player::RouteDisposition::Playable;
    std::vector<player::AudioCandidate> audioCandidates;
    // Requested, last observed and qualified positions are separate facts.
    // positionNs is the last presentation observed; it is only checkpoint
    // eligible when positionVerified is true (it belongs to the current
    // segment). After a seek the pre-seek sample stays observed but is no
    // longer eligible.
    int64_t requestedPositionNs = 0;
    bool hasObservedPosition = false;
    int64_t observedPositionNs = 0;
    bool hasPosition = false;
    int64_t positionNs = 0;
    bool positionVerified = false;
    bool hasLanding = false;
    int64_t landingNs = 0;
    int64_t landingTargetNs = 0;
    int64_t durationNs = 0;
    bool firstFrameSeen = false;
    // Observed transport and HDR evidence (all false/null = unknown).
    bool loadCompleted = false;
    bool playAccepted = false;
    bool playingObserved = false;
    player::HdrEvidence hdr;
    uint64_t fedVideo = 0, fedAudio = 0, skipped = 0, refused = 0;
};

// Owns one playback attempt: source resolution, demuxer open, route plan and
// the shared player::PlaybackCore (the same machinery the M1 harness proved
// on device). Everything this class reports comes from observed adapter
// evidence; refusals are errors, never successes.
class PlayerSession {
public:
    PlayerSession(player::Demuxer& demux, std::unique_ptr<player::PipelineAdapter> pipeline);
    ~PlayerSession();
    PlayerSession(const PlayerSession&) = delete;
    PlayerSession& operator=(const PlayerSession&) = delete;

    // Admitted once per attempt: a second open while the session is live (or
    // awaiting cleanup) is refused, never a silent reset.
    bool open(const PlaybackRequest& request, std::string& error);
    // Same open with an explicit audio track choice (the stream index of a
    // candidate). Required when open() stopped at AudioChoiceRequired; the
    // session never picks a track for the viewer.
    bool openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                       std::string& error);
    // Resolve an AudioChoiceRequired decision on the already opened resource:
    // no second demux open and no silent substitution. Refused outside the
    // ChoosingAudio phase.
    bool chooseAudio(int streamIndex);
    // Admits a resume: only a Paused attempt can play.
    bool play();
    bool pause();
    // Admits a seek from Playing, Paused or an earlier pending seek; refused
    // while draining or terminal.
    bool seekToNs(int64_t targetNs);
    // Teardown: unload once, then publish the cleanup result. `reason` only
    // names the outcome when none was observed yet (natural end and failure
    // are never rewritten).
    bool stop(std::string& cleanupError,
              SessionOutcome reason = SessionOutcome::UserStop);
    // Frame-loop service (ingest + feed + lifecycle).
    bool tick(int64_t nowNs);
    const SessionSnapshot& snapshot() const { return snapshot_; }
    const player::RoutePlan& route() const { return route_; }

private:
    bool begin(const PlaybackRequest& request, int audioStreamIndex, std::string& error);
    bool startCore(int audioStreamIndex, std::string& error);
    void terminalFailure(const std::string& why);
    void publish();
    void publishRoute();

    player::Demuxer& demux_;
    std::unique_ptr<player::PipelineAdapter> pipeline_;
    std::unique_ptr<player::PlaybackCore> core_;
    player::RoutePlan route_;
    SessionSnapshot snapshot_;
    PlaybackRequest request_;
    bool pipelineLoaded_ = false;
};

} // namespace media
