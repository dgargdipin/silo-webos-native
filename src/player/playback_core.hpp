#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "player/demuxer.hpp" // StreamInfo (probe inventory)
#include "player/load_payload.hpp"
#include "player/media_io.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

namespace player {

// What the route can do, decided before any pipeline call so a refusal is
// never discovered after quality was dropped.
enum class RouteDisposition {
    Playable,
    // The highest-priority programme track has no route but another original
    // track does: the viewer must choose. Never resolved automatically.
    AudioChoiceRequired,
    Unsupported,
};

// One audio track the file carries and the wire codec it would be routed as.
// Candidates are what a choice UI lists; they are never auto-selected.
struct AudioCandidate {
    int streamIndex = -1;
    std::string codec;     // FFmpeg source name ("truehd", "aac", ...)
    std::string wireCodec; // pipeline name; "" = no route
    bool supported = false;
    int channels = 0;
    int sampleRate = 0;
    // Container intent: a commentary/accessibility track is a candidate the
    // viewer may pick, never the programme an automatic selection falls back to.
    StreamRole role = StreamRole::Main;
    bool defaultTrack = false;
};

struct RoutePlan {
    RouteDisposition disposition = RouteDisposition::Playable;
    // Video (exactly one stream; multi-track files are refused rather than
    // interleaved into one queue).
    int videoStreamIndex = -1;
    std::string videoSourceCodec; // FFmpeg source name ("h264", "hevc", ...)
    std::string videoCodec;       // pipeline name ("H264"/"HEVC"/"AV1"...)
    int videoProfile = 0;         // container/codec profile as reported
    int width = 0, height = 0;
    int fpsRate = 0, fpsScale = 0;
    bool needAnnexB = false; // H.264/HEVC need AVCC -> Annex-B
    // Dolby Vision: profile > 0 means the route is DV (native or DV-only).
    // dolbyDualTrack is only set when a separate enhancement-layer track was
    // observed; el_present_flag alone does not prove one.
    int dolbyProfile = 0;
    bool dolbyDualTrack = false;
    // HDR/DV metadata the stream declares, verbatim (setHdrInfo source).
    HdrMetadata hdr;
    // Audio: the single active route. streamIndex -1 with hasAudioStreams
    // false means the file has no audio at all; with AudioChoiceRequired it
    // means nothing is routed yet.
    AudioRoute audio;
    std::vector<AudioCandidate> audioCandidates;
    bool hasAudioStreams = false;
    int64_t durationNs = 0;
    // Why this route is not Playable (the reason, not a warning, also for an
    // AudioChoiceRequired decision).
    std::string error;

    bool playable() const { return disposition == RouteDisposition::Playable && error.empty(); }
};

// Pure route decision over a stream inventory (no demux reads, no pipeline),
// exposed so tests can script inventories a fixture cannot carry.
// chosenAudioStream > -1 resolves an explicit viewer choice; it must name a
// supported original track or the plan refuses.
RoutePlan planPlaybackRoute(const std::vector<StreamInfo>& streams, int64_t durationNs,
                            int chosenAudioStream = -1);
// Route decision over an opened demuxer's inventory (probe result only, no
// media reads).
RoutePlan planPlaybackRoute(const Demuxer& demux, int chosenAudioStream = -1);

// Every clock field here is nanoseconds of one monotonic clock: the caller
// supplies the same unit to tick(), and the core never mixes units.
struct CoreConfig {
    // Injectable monotonic clock; steady_clock by default.
    std::function<int64_t()> clockNs;
    // Load budget: from start() until LOADCOMPLETED.
    int64_t loadTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // Starting budget: from the observed LOADCOMPLETED until this attempt's
    // Play was accepted and playback was observed. A resume restarts it: an
    // accepted resume stays pending until fresh transport observation.
    // Separate from Load so a late load cannot consume the transport budget.
    int64_t startingTimeoutNs = 10LL * 1000 * 1000 * 1000;
    int64_t firstFrameTimeoutNs = 20LL * 1000 * 1000 * 1000;
    int64_t stallTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // A presentation PTS that does not advance for this long (while frame
    // callbacks keep arriving) is a frozen media clock, not progress.
    int64_t presentationStallTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // Seek landing budget, measured in active playback only (a paused seek
    // keeps its requirement without consuming it).
    int64_t landingTimeoutNs = 10LL * 1000 * 1000 * 1000;
    // A presentation from the new segment counts as a landing only within
    // this distance of the requested target. A keyframe seek may land before
    // the target, but a sample that far away is evidence the seek did not
    // move (e.g. a 15 s seek still presenting the old segment's zero).
    int64_t landingToleranceNs = 5LL * 1000 * 1000 * 1000;
    int64_t drainTimeoutNs = 15LL * 1000 * 1000 * 1000;
    int maxReadsPerTick = 64;
    // Upper bound for one packet; clamped to the destination queue's byte
    // capacity (a packet above it can never be queued).
    size_t maxPacketBytes = 16u * 1024u * 1024u;
    QueueLimits videoLimits;
    QueueLimits audioLimits;
    // Feed pacing/backpressure policy (lead targets, feed-ahead horizon).
    FeedSchedulerConfig feed;
};

enum class CoreState { Idle, Loading, Playing, Paused, Draining, Done, Failed };

// What is actually known about HDR/DV delivery. Four independent facts: the
// container metadata is preserved in the route, the pipeline accepted the
// signalling call, frames were observed being decoded, and the output mode
// (panel/receiver) is confirmed. The last one is never inferred: it stays
// unknown until something observes the display mode itself.
struct HdrEvidence {
    bool metadataPreserved = false;  // route carries the stream's metadata
    // The firmware accepted the signalling call (HdrSignalling::Accepted). A
    // payload merely stored for a later callback is Pending, not accepted.
    bool signallingAccepted = false;
    bool decodingObserved = false;   // a frame was observed on an HDR route
    std::optional<bool> outputModeConfirmed; // null = unobserved
};

struct CoreSnapshot {
    CoreState state = CoreState::Idle;
    std::string error;
    // Presentation is published only from pipeline callbacks. `presentationNs`
    // is the last sample observed, which may belong to a superseded segment.
    bool hasPresentation = false;
    int64_t presentationNs = 0;
    // Requested start/seek target. Never a substitute for an observation.
    int64_t requestedStartNs = 0;
    // Resume evidence: the genuine-PLAYING count the resume baselined before its
    // Play call, and whether that resumed transport is still unobserved.
    uint64_t resumeCallbackBase = 0;
    bool resumePending = false;
    // A seek/resume is owing a landing; the pre-seek sample is not evidence.
    bool seekPending = false;
    // Qualified landing: a presentation from the segment the seek set up,
    // inside landingToleranceNs of the target.
    bool hasLanding = false;
    int64_t landingNs = 0;
    int64_t landingTargetNs = 0;
    // Presentation that belongs to the current segment and may be persisted
    // or displayed as the current position.
    bool hasVerifiedPosition = false;
    int64_t verifiedPositionNs = 0;
    bool firstFrameSeen = false;
    // Observed transport evidence for this attempt (never assumed).
    bool loadCompleted = false;
    bool playAccepted = false;
    bool playingObserved = false;
    uint64_t segment = 0; // pipeline generation of the accepted segment setup
    HdrEvidence hdr;
    bool eosRequested = false;
    uint64_t fedVideo = 0, fedAudio = 0, refused = 0;
    // Packets that reached the session but are not part of the active route
    // (other audio tracks, subtitles, unknown/data streams).
    uint64_t skipped = 0;
    // Packets dropped because they belong to a superseded attempt or segment
    // (never fed, never counted as media).
    uint64_t stale = 0;
    // Media I/O reported cancellation: the attempt ended because it was
    // cancelled, which is not a natural end and not a playback error.
    bool cancelled = false;
    // Scheduler's next eligible feed; 0 when something can be fed now.
    int64_t nextWakeDelayNs = 0;
};

// Exact EOS completion: the request this layer reserved, settled in the
// generation that reserved it, with nothing still pending.
bool eosCompletionProven(const PipelineStats& stats, uint64_t requestId,
                         uint64_t generation);

// Bounded proof that the producer reclaimed the attempt and acknowledged its
// close. The producer owns its thread, so nothing here joins it; false means
// reclamation was not proven within the budget.
bool waitMediaClosed(MediaIo& io, AttemptKey key, std::chrono::milliseconds timeout);

// One direct-play attempt over a media I/O producer and a pipeline adapter:
// route plan, single owner of initial Play, packet-conserving ingest (per-stream
// filtering, retained rejected packets), scheduler-paced feeding, EOS lifecycle
// with settlement, and timeouts that fail loudly. Every state derives from
// observed adapter or media-I/O evidence; nothing is assumed.
//
// The core never opens, probes, reads, seeks or converts media itself: it
// consumes the inventory the producer published and posts commands to the
// MediaIo. All blocking work (and Annex-B conversion) belongs to the producer.
class PlaybackCore {
public:
    struct StartSpec {
        int64_t startNs = 0;
        std::string windowId;
        // Explicit audio choice (planPlaybackRoute's chosenAudioStream).
        int audioStreamIndex = -1;
    };

    // `inventory` is the immutable probe result published (Opened) for `key`;
    // every command this core posts carries that same attempt identity.
    PlaybackCore(MediaIo& io, AttemptKey key, std::shared_ptr<const OpenedMedia> inventory,
                 PipelineAdapter& pipe, CoreConfig cfg = {});
    PlaybackCore(const PlaybackCore&) = delete;
    PlaybackCore& operator=(const PlaybackCore&) = delete;

    // Plan from the inventory + post the selected-stream prepare (which seeks)
    // + Load. Play stays owned by the adapter's LOADCOMPLETED path; this never
    // issues a duplicate Play. A refused HDR signalling call fails the attempt
    // before the first feed.
    bool start(const StartSpec& spec, std::string& error);
    // Ingest/feed/lifecycle step. Called once per frame with the same clock
    // unit (nanoseconds) start/seek/resume use.
    void tick(int64_t nowNs);
    bool pause(std::string& error);
    bool resume(std::string& error);
    // Refused while draining or terminal (only a current segment can seek).
    // Admitted: advances the attempt's segment, so the seek command, its
    // evidence and every later filter carry the new one. A repeat of the target
    // the current position is already verified at is a no-op.
    bool seek(int64_t targetNs, std::string& error);
    // Cancel + close the media attempt (the producer owns reclamation; this
    // never joins it), wait bounded for the close acknowledgement, then unload
    // the pipeline. The playback outcome (Done/Failed) and its error are never
    // overwritten by a teardown result.
    bool stop(std::string& cleanupError);

    const CoreSnapshot& snapshot() const { return snap_; }
    // The adapter's observed statistics for this attempt. /state publishes
    // these instead of an assumed default, so an unobserved counter is never
    // reported as zero-from-the-firmware.
    PipelineStats pipelineStats() const { return pipe_.stats(); }
    // The attempt identity this core currently posts commands with (advances on
    // seek). The owner uses it for the close it requests and waits for.
    AttemptKey attemptKey() const { return key_; }
    const RoutePlan& route() const { return route_; }

private:
    void fail(const std::string& why);
    // Consume the producer's control evidence: Opened/Prepared/SeekCompleted
    // open the landing gate, EndOfInput carries the watermark, and
    // Failed/Cancelled/Closed are explicit outcomes rather than a quiet end.
    void serviceIo();
    // Transport readiness for one coherent adapter sample: the current
    // pipeline admits elementary data (A9's `feedReady` fact), independent of
    // the PLAYING callback.
    bool feedReady(const PipelineStats& st) const;
    // Whether this attempt may submit media now: an eligible phase, the same
    // segment, acknowledged producer setup, accepted transport and no blocking
    // or refused HDR declaration.
    bool mayPump(const PipelineStats& st) const;
    // Pop handed-off packets into the queues, bounded per tick and paced by
    // the scheduler; nothing is converted or decoded here.
    bool drainFromIo(int64_t nowNs);
    void feedQueues(int64_t nowNs);
    bool pushPacket(Packet&& pkt);
    void serviceLifecycle(int64_t nowNs);
    void enterDraining(int64_t nowNs);
    // Capture the post-setup evidence baselines: only a presentation from this
    // segment, within the target tolerance, can satisfy the landing.
    void armLanding(int64_t targetNs);
    int64_t nowNs() const;

    MediaIo& io_;
    AttemptKey key_;
    std::shared_ptr<const OpenedMedia> inventory_;
    PipelineAdapter& pipe_;
    CoreConfig cfg_;
    RoutePlan route_;
    FeedScheduler sched_;
    PacketQueue videoQ_;
    PacketQueue audioQ_;
    std::optional<Packet> pending_; // queue-rejected packet, retained verbatim
    CoreSnapshot snap_;
    bool eofSeen_ = false;      // EndOfInput observed from the producer
    uint64_t eofWatermark_ = 0; // last sequence the producer pushed
    // The final video packet was accepted and presented, and no more video can
    // arrive: what follows is a legitimate audio tail, not a stalled picture.
    bool audioTail_ = false;
    bool hasFedVideoPts_ = false;
    int64_t lastFedVideoPtsNs_ = 0;
    bool tailProgressed_ = false;
    uint64_t lastSeq_ = 0;      // highest sequence popped from the producer
    bool eosSent_ = false;
    bool awaitingLanding_ = false; // seek issued, no qualified presentation yet
    // The producer acknowledged the current setup (Prepared / SeekCompleted).
    // Until then a presentation is not landing evidence (the new segment is not
    // proven to be reading yet), and no media is pumped into a segment whose
    // setup was never acknowledged.
    bool producerSetupAcknowledged_ = false;
    // A resume is pending until a PLAYING callback arrives after it: an
    // accepted Play is readiness, never transport observation.
    bool resumePending_ = false;
    uint64_t resumeTransportBase_ = 0;
    int64_t setupTargetNs_ = -1; // target the pending setup was posted for
    int64_t stageStartNs_ = 0;     // load/drain stage origin
    int64_t startingStartNs_ = 0;  // observed LOADCOMPLETED origin
    // Absolute: transport acceptance can never defer the first frame.
    int64_t firstFrameDeadlineNs_ = 0;
    int64_t lastProgressNs_ = 0; // last fresh frame/presentation evidence
    int64_t lastFrameCallbackNs_ = 0;
    int64_t lastPresentationNs_ = 0;
    int64_t lastPresentationAdvanceNs_ = 0;
    int64_t regressionStartNs_ = 0;
    bool regressing_ = false;
    bool havePresentation_ = false;
    int64_t lastTickNs_ = 0;
    int64_t activeNs_ = 0; // active playback only (paused time excluded)
    int64_t landingArmedActiveNs_ = 0;
    int64_t landingTargetNs_ = 0;
    // Pre-seek presentation, when one was observed: a new segment's sample must
    // be nearer the requested target than this, so a short seek cannot certify
    // an unchanged position.
    int64_t landingBaselineNs_ = 0;
    bool landingBaselineValid_ = false;
    uint64_t landingFrameBase_ = 0;
    uint64_t landingGeneration_ = 0;
    uint64_t lastFrameReady_ = 0;
    uint64_t eosRequestId_ = 0;
    uint64_t eosGeneration_ = 0;
};

} // namespace player
