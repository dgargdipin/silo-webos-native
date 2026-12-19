#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "media/media_source.hpp"
#include "player/chapter_navigation.hpp"
#include "player/media_io.hpp"
#include "player/playback_core.hpp"
#include "player/pipeline_adapter.hpp"
#include "player/subtitle_service.hpp"

namespace media {

// Where the attempt is. Operations are admitted by phase; completion is only
// ever published from observed evidence (a pipeline callback, a qualified
// landing, a settled EOS), so an operation returning true never means done.
enum class SessionPhase {
    Idle,
    Opening,
    ChoosingAudio,
    // The probe inventory is published and nothing is playing yet: the caller
    // decides the start position and the audio track, then continueOpen().
    AwaitingStartDecision,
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

// How far this attempt's teardown got. The work runs on the attempt's own
// thread (see PlayerSession::beginStop), so `started` and `completed` are the
// frame loop's only view of it: it never waits for the media close or the
// pipeline unload.
struct TeardownProgress {
    bool started = false;
    // Set by the teardown thread last, after everything below is written: a
    // reader that sees the completion sees the measured result with it.
    std::atomic<bool> completed{false};
    bool succeeded = false;
    int64_t durationUs = 0;
    std::string error;

    // Cleared by the frame thread before it starts the teardown thread.
    void reset() {
        started = false;
        completed = false;
        succeeded = false;
        durationUs = 0;
        error.clear();
    }
};

// Legacy single-value projection of phase/outcome for the current production
// caller (src/main.cpp). The authoritative state is `phase` + `outcome`.
enum class SessionState { Idle, Ready, Playing, Paused, Stopped, Failed };

struct SessionConfig {
    // Open budget: from the first tick after open() until the producer
    // publishes the probe inventory. The caller is never blocked on the
    // network; the deadline is enforced across ticks.
    int64_t openTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // Attempt identity allocated by the application (one id per playback
    // attempt, unique for its lifetime). Non-zero: this attempt uses exactly
    // that id for its media commands, packets, callbacks and snapshot, so the
    // worker and the evidence agree on one identity. 0: the session numbers
    // the attempt itself.
    uint64_t attemptId = 0;
    // Opt in to the decision point between the probe and the pipeline: once the
    // immutable inventory exists the session waits in AwaitingStartDecision for
    // continueOpen(), which uses the same demux attempt. Off by default, so a
    // caller that does not ask keeps automatic startup.
    bool awaitStartDecision = false;
    // Face the subtitle renderer registers before it resolves a family: the app
    // ships one. Empty: the packaged face (player::defaultSubtitleFontPath()); a
    // path that is not a readable face refuses a text selection with
    // SubtitleError::NoFont instead of drawing nothing.
    std::string subtitleFontPath;
    // The display surface the subtitles are laid out against: libass positions
    // cues, scales fonts and applies margins against the canvas, so it is the
    // screen and not the video. 0 = the caller observed no display size: the
    // canvas falls back to the routed video and says so in `degradation`.
    int displayWidth = 1920;
    int displayHeight = 1080;
    // Live renewal callback: invoked from the owning RangeAvio prefetch thread
    // with (attempt, oldGrantGeneration). Must be thread-safe and non-blocking;
    // the production path posts the request to the grant service.
    std::function<void(uint64_t attempt, uint64_t oldGeneration)>
        onDirectPlayRenewalRequested;
    // Adaptive two-lane Auto transport (default Auto; Single override). The
    // RangeAvio strict identity guard still keeps legacy/manual links single.
    player::TransportMode transportMode = player::TransportMode::Auto;
};

struct SessionSnapshot {
    SessionPhase phase = SessionPhase::Idle;
    SessionOutcome outcome = SessionOutcome::None;
    CleanupResult cleanup = CleanupResult::NotRequired;
    std::string cleanupError;
    // Legacy projection, see SessionState above.
    SessionState state = SessionState::Idle;
    std::string error;
    // What is holding playback right now, separate from what the viewer asked
    // for: a refill is the player's own hold, never a user pause, and a stall it
    // could not recover from ends the attempt with a named reason.
    player::HoldReason holdReason = player::HoldReason::None;
    // Typed terminal reason from the core (REFILL_TIMEOUT for the 20 s
    // involuntary refill deadline). None when the attempt ended any other way.
    player::TerminalReason terminalReason = player::TerminalReason::None;
    int64_t holdSinceNs = 0;
    uint64_t holdCount = 0;
    uint64_t underruns = 0;
    int64_t bufferedVideoBytes = 0;
    int64_t bufferedAudioBytes = 0;
    // Attempt identity: increments once per open(); the evidence record uses
    // it to tell a retained terminal attempt from a newer one.
    uint64_t attempt = 0;
    uint64_t segment = 0;
    int videoStream = -1;
    int audioStream = -1;
    // Route decision the session stopped at. AudioChoiceRequired means the
    // file was opened but nothing is playing: the viewer picks a candidate.
    // Only meaningful once dispositionKnown is true: before the probe
    // inventory there is no decision to report, only an undecided attempt.
    player::RouteDisposition disposition = player::RouteDisposition::Playable;
    bool dispositionKnown = false;
    std::vector<player::AudioCandidate> audioCandidates;
    // Requested, last observed and qualified positions are separate facts.
    // observedPositionNs is the last presentation of the current segment and
    // is unset while a new segment has no picture. positionNs is checkpoint
    // eligible only with positionVerified: it belongs to this file, transport
    // was genuinely observed, and after a landing the picture has advanced.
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
    // A qualified landing can drive the timeline and captions before further
    // advancement makes it safe to update progress. Never use this projection
    // for a checkpoint, retry anchor, or a claim that transport has resumed.
    std::optional<int64_t> displayPosition() const noexcept {
        switch (phase) {
            case SessionPhase::Starting:
            case SessionPhase::Playing:
            case SessionPhase::Pausing:
            case SessionPhase::Paused:
            case SessionPhase::Draining:
                if (hasPosition && positionVerified) return positionNs;
                if (hasLanding && hasObservedPosition && firstFrameSeen) return landingNs;
                break;
            default:
                break;
        }
        return std::nullopt;
    }
    // Observed transport and HDR evidence (all false/null = unknown).
    bool loadCompleted = false;
    bool playAccepted = false;
    bool playingObserved = false;
    player::HdrEvidence hdr;
    uint64_t fedVideo = 0, fedAudio = 0, skipped = 0, refused = 0;
    // Packets the media producer handed off that this attempt did not use
    // (superseded attempt/segment).
    uint64_t stale = 0;
    // The subtitle worker's published state, nulls included: /state publishes it
    // as the `subtitles` object (see player::subtitleStateJson).
    player::SubtitleService::State subtitles;
    // This attempt's HTTP transport evidence (bytes, windows, rolling
    // throughput, wait vs copy time, window size); null for a local source.
    std::optional<player::RangeAvio::Stats> io;
    // Ether direct-play evidence: Selected -> Bytes verified -> Playing, with
    // only redacted/safe fields. Never contains media URL, raw validator,
    // renewal handle or bearer credential.
    media::DirectPlayEvidence directPlay;
};

// Owns one playback attempt: source resolution, the media producer's probe
// inventory, the route plan and the shared player::PlaybackCore (the same
// machinery the M1 harness proved on device). All media I/O belongs to the
// player::MediaIo producer, so nothing here opens, reads or converts media on
// the caller thread. Everything this class reports comes from observed
// adapter/producer evidence; refusals are errors, never successes.
class PlayerSession {
public:
    PlayerSession(player::MediaIo& io, std::unique_ptr<player::PipelineAdapter> pipeline,
                  SessionConfig cfg = {});
    ~PlayerSession();
    PlayerSession(const PlayerSession&) = delete;
    PlayerSession& operator=(const PlayerSession&) = delete;

    // Admitted once per attempt: a second open while the session is live (or
    // awaiting cleanup) is refused, never a silent reset. Admits the source
    // and the producer's open; the probe inventory arrives in tick(), which is
    // also where the open deadline is enforced.
    bool open(const PlaybackRequest& request, std::string& error);
    // Same open with an explicit audio track choice (the stream index of a
    // candidate). Required when open() stopped at AudioChoiceRequired; the
    // session never picks a track for the viewer.
    bool openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                       std::string& error);
    // Resolve an AudioChoiceRequired decision on the already opened resource:
    // no second media open and no silent substitution. Refused outside the
    // ChoosingAudio phase.
    bool chooseAudio(int streamIndex);
    // Start playback on the resource the probe already opened, at `startNs`
    // (the resume position; < 0 clamps to 0) and with an optional explicit
    // audio stream (-1 keeps the planned one). Uses the SAME demux attempt: the
    // prepare seeks, it never reopens. Refused outside AwaitingStartDecision,
    // and an unplayable route keeps the session there so another choice can be
    // made.
    bool continueOpen(int64_t startNs, int audioIndex = -1);
    // Jump to chapter `index` through the ordinary seek path: the requested
    // target and the position actually observed stay separate facts. False for
    // an unknown chapter or a phase that refuses a seek.
    bool seekChapter(int index);
    // Admits a resume: only a Paused attempt can play.
    bool play();
    bool pause();
    // Admits a seek from Playing, Paused or an earlier pending seek; refused
    // while draining or terminal.
    bool seekToNs(int64_t targetNs);
    // Teardown: cancel + close the media attempt, unload once, then publish the
    // cleanup result. `reason` only names the outcome when none was observed yet
    // (natural end and cancellation are never rewritten).
    bool stop(std::string& cleanupError,
              SessionOutcome reason = SessionOutcome::UserStop);
    // The same teardown without the wait: the subtitle worker join, the bounded
    // media close and the pipeline unload run on the attempt's own thread, so
    // Back (and a failed attempt) never freeze the frame loop under a stalled
    // link. True = admitted; a second call while it is running is refused
    // instead of restarted. Observe teardown()/stopping(), then finishStop().
    bool beginStop(SessionOutcome reason = SessionOutcome::UserStop);
    const TeardownProgress& teardown() const { return teardown_; }
    bool stopping() const { return teardown_.started && !teardown_.completed; }
    // Adopt a completed teardown into the terminal snapshot (cleanup result,
    // terminal adapter sample, destroyed attempt). False while it is still
    // running or when it already resolved.
    bool finishStop(std::string& cleanupError);
    // Frame-loop service (open evidence + ingest + feed + lifecycle).
    bool tick(int64_t nowNs);
    const SessionSnapshot& snapshot() const { return snapshot_; }
    // Private live direct-play transport bridge (null before any grant-bound
    // open or after a non-grant open). Shared with RangeAvio; safe to poll.
    std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> directPlayControl() const {
        return directPlayControl_;
    }
    // Observed adapter statistics: the live sample while the attempt still owns
    // its core, the retained terminal sample afterwards (never defaults).
    player::PipelineStats pipelineStats() const;
    // Terminal sample retained across teardown. `hasTerminalSample()` is false
    // until stop() has taken it, so an unobserved sample is never published as
    // measured zeros. The playback outcome and the cleanup result stay separate
    // fields of the snapshot.
    bool hasTerminalSample() const { return hasTerminalSample_; }
    const SessionSnapshot& terminalSnapshot() const { return terminalSnapshot_; }
    const player::PipelineStats& terminalStats() const { return terminalStats_; }
    const player::RoutePlan& route() const { return route_; }
    // The immutable chapter list of the open resource, built once from the probe
    // inventory; null before the inventory exists.
    const player::ChapterNavigation* chapters() const { return chapters_.get(); }
    // The immutable probe inventory of the open resource; null until the
    // producer publishes it (and after a new open starts).
    std::shared_ptr<const player::OpenedMedia> inventory() const { return inventory_; }

    // Subtitles are selected independently of the A/V attempt (its own
    // revision in addition to the session/segment identity), so a
    // subtitle-only change never flushes healthy video/audio. What the request
    // became is observable in subtitleSelection(); a selection that cannot be
    // initialized leaves the previous one applied and reports why.
    bool selectSubtitle(int streamIndex);
    bool disableSubtitles();
    const player::SelectionResult& subtitleSelection() const { return subtitleSelection_; }
    // P0-9 subtitle controls. Delay/size/offset/background are applied through
    // the subtitle worker; Reset clears overrides while the selected track
    // stays untouched. Controls requested before a track is selected are kept
    // and handed to the service when it is created.
    bool setSubtitleControls(const player::SubtitleControls& controls);
    const player::SubtitleControls& subtitleControls() const { return subtitleControls_; }
    bool subtitleStyleSupported() const;
    std::string subtitleStyleReason() const;
    // Audio selection is a transaction over the running attempt, not a flag:
    // the candidate is qualified through planPlaybackRoute (an unsupported one
    // is refused and the audio that was playing keeps playing), the pipeline is
    // retired and reloaded for the requested stream at the captured position,
    // and the switch is committed only from the preparation acknowledgement,
    // target audio the pipeline accepted near that position and a fresh
    // verified landing. True means admitted; what it became, and which track is
    // proven to decode, is audioSelection().
    bool selectAudio(int streamIndex);
    const player::AudioSelectionResult& audioSelection() const { return audioSelection_; }
    // The verified clock the subtitle worker composes against. Only a
    // presentation that belongs to the current segment is published: a
    // pre-seek sample is not a position and is never used as one.
    player::SubtitleClockSample subtitleClock() const;
    // The subtitle state `/state` publishes (see player::subtitleStateJson).
    player::SubtitleService::State subtitleState() const;
    std::string subtitleStateJson() const;
    // Where the composed overlay goes: the frame loop that owns GL binds this to
    // Surface::setSubtitleFrame. It is called from tick() at most once per new
    // render serial — so one upload per composed overlay, never a stale one —
    // and it is how a seek or "off" reaches the screen as a cleared overlay. Only
    // an overlay this sink took is published as visible (see subtitleState()).
    void setSubtitleOverlaySink(std::function<void(const player::SubtitleFrame&)> sink);

private:
    bool begin(const PlaybackRequest& request, int audioStreamIndex, std::string& error);
    // Consume the producer's open evidence and start once the inventory exists.
    void pumpOpen(int64_t nowNs);
    bool startCore(int audioStreamIndex, int64_t startNs, std::string& error);
    void terminal(const std::string& why, SessionOutcome outcome);
    void terminalFailure(const std::string& why);
    void publish();
    void publishRoute();
    // Publish the verified clock to the subtitle worker; nothing is composed on
    // the frame thread.
    void syncSubtitles();
    // Hand the newest composed overlay to the GL owner, when the serial changed,
    // and publish it as visible only once that owner took it.
    void pumpSubtitleOverlay();
    // Take the displayed cue away on this call (seek, off, teardown): the GL
    // owner is handed an explicit cleared frame here, never on a later tick.
    void withdrawSubtitleOverlay();
    // The teardown body that runs on the attempt's own thread: it touches this
    // attempt's producer, retained cues and callback registration, and nothing
    // that belongs to a newer attempt.
    void runTeardown();
    // Publish typed playback demand / pause / seek / near-EOF / retained-cache
    // facts to the adaptive transport; no URLs or validators cross this seam.
    void updateAdaptiveActivity();

    player::MediaIo& io_;
    player::AttemptKey key_;
    std::shared_ptr<const player::OpenedMedia> inventory_;
    std::shared_ptr<const player::ChapterNavigation> chapters_;
    std::unique_ptr<player::PipelineAdapter> pipeline_;
    std::unique_ptr<player::PlaybackCore> core_;
    player::RoutePlan route_;
    SessionSnapshot snapshot_;
    SessionConfig cfg_;
    PlaybackRequest request_;
    bool ioOpen_ = false; // the producer still owns an attempt for key_
    bool pipelineLoaded_ = false;
    // The attempt's teardown, observed by the frame loop and run by this
    // attempt's own thread (see beginStop). The payload is written by that
    // thread before it publishes `completed`, so a reader that saw the
    // completion also sees what it measured.
    TeardownProgress teardown_;
    std::thread teardownThread_;
    int requestedAudioStream_ = -1;
    int64_t openStartedNs_ = -1;
    SessionSnapshot terminalSnapshot_;
    player::PipelineStats terminalStats_;
    bool hasTerminalSample_ = false;
    // Created on the first subtitle selection, so an attempt that never uses
    // subtitles pays for nothing.
    std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> directPlayControl_;
    std::shared_ptr<player::RangeAvio::PlaybackTransportControl> adaptiveControl_;
    bool refillDeadlineActive_ = false;
    // Measured forward demand: bytes read per verified media second during
    // continuing playback. File-average bytes/duration stays only as the
    // initial fallback until one measured interval exists. Reset on pause/seek
    // (not bridged across discontinuities).
    bool demandSampleValid_ = false;
    int64_t demandLastPositionNs_ = 0;
    uint64_t demandLastBytesRead_ = 0;
    double measuredDemandBytesPerSecond_ = 0.0;
    std::unique_ptr<player::SubtitleService> subtitle_;
    std::function<void(const player::SubtitleFrame&)> subtitleOverlaySink_;
    player::SelectionResult subtitleSelection_;
    player::SubtitleControls subtitleControls_;
    player::AudioSelectionResult audioSelection_;
};

} // namespace media
