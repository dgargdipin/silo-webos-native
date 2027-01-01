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

// What is holding playback, separated from what the viewer asked for (play or
// pause). None means nothing internal holds the picture; InitialFill is the
// startup window before playback is observed running; Refilling is an
// exhausted cushion the firmware was paused for; Seeking and Switching are the
// two transitions that invalidate any older hold and its fill goal.
enum class HoldReason { None, InitialFill, Refilling, Seeking, Switching };
const char* holdReasonName(HoldReason reason);

// The typed reason an attempt reached Failed from an observed core decision.
// Never parsed from the error text: None means no typed terminal reason (an
// unknown or unclassified failure stays null in evidence).
enum class TerminalReason { None, RefillTimeout };
const char* terminalReasonName(TerminalReason reason);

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

// What an audio selection request became, as the switch transaction observed
// it. This is the audio transaction's own type: a subtitle selection publishes
// its own result (SubtitleService::SelectionResult), and merging the two would
// publish one transaction's facts as the other's.
enum class AudioSelectionState {
    Idle,      // no request in this attempt
    Pending,   // admitted, the switch is posted but not proven yet
    Applied,   // proven by the producer and the pipeline, see activeIndex
    Refused,   // did not take effect; the track that was playing plays again
    Restoring, // the target could not be proven and is being rolled back
    Failed,    // the rollback failed too: a playback error, never a claimed success
};

struct AudioSelectionResult {
    // The track revision this transaction posted (0 = none yet): its request
    // identity. Published once at admission and never rewritten, so a later
    // request cannot overwrite it and a stale acknowledgement cannot match it.
    uint64_t revision = 0;
    int requestedIndex = -1;
    // The track the pipeline is proven to decode, never the request; -1 when no
    // route could be established at all.
    int activeIndex = -1;
    AudioSelectionState state = AudioSelectionState::Idle;
    std::string reason;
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
    int64_t landingTimeoutNs = 20LL * 1000 * 1000 * 1000;
    // A presentation from the new segment counts as a landing only within
    // this distance of the requested target. Backward keyframe seeks
    // (AVSEEK_FLAG_BACKWARD) on 4K HEVC/BDRemux streams legitimately snap
    // 6-10 s before the target, so backward tolerance is wider while forward
    // overshoot stays strict.
    int64_t landingToleranceNs = 5LL * 1000 * 1000 * 1000;
    int64_t landingBackToleranceNs = 16LL * 1000 * 1000 * 1000;
    int64_t drainTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // Audio switch budget, measured in active playback only: the time in which
    // SelectCompleted plus accepted target audio near the reprime point must
    // arrive before the previous track is restored. A switch posted while
    // paused keeps its budget until the resume feeds the target track.
    int64_t audioSwitchTimeoutNs = 20LL * 1000 * 1000 * 1000;
    int maxReadsPerTick = 64;
    // Upper bound for one packet; clamped to the destination queue's byte
    // capacity (a packet above it can never be queued).
    size_t maxPacketBytes = 16u * 1024u * 1024u;
    // Per-lane cushion policy (see packet_queue.hpp for the measured sizing).
    QueueLimits videoLimits = defaultVideoQueueLimits();
    QueueLimits audioLimits = defaultAudioQueueLimits();
    // Wall-clock budget a cushion refill may consume before the attempt stops
    // with a named reason instead of buffering forever.
    int64_t holdBudgetNs = 20LL * 1000 * 1000 * 1000;
    // Duration-based refill target & starvation guard: a fixed 24 MiB target is
    // ~2 s on a 90 Mbit/s remux, but 13-24 s on a 10-15 Mbit/s WEB-DL — which
    // would blow past the 20 s hold budget even when plenty of media is queued.
    int64_t refillTargetDurationNs = 4LL * 1000 * 1000 * 1000;
    int64_t starvedDurationNs = 1500LL * 1000 * 1000;
    // Firmware lead marks, in milliseconds. A lead of 1.5 s is data the decoder
    // can still spend; at 0.5 s it is about to run dry and the firmware starts
    // dropping frames. Measured on the 2160p remux: healthy runs held 1.5-1.6 s,
    // starving runs sat at 0.0-0.4 s with 4-12 drops/s.
    int64_t healthyLeadMs = 1500;
    int64_t starvedLeadMs = 500;
    // A cushion counts as "once healthy" from this mark, not from the healthy
    // mark: a source that never reaches 1.5 s must still be able to hold when it
    // collapses, otherwise a slow start drops frames silently and no hold ever
    // fires (measured on a throttled 4K source: lead 0.4 s, drops, no hold).
    int64_t establishedLeadMs = 600;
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
    // Six independent observations. None is inferred from another: a non-empty
    // payload proves only that the source carried metadata, never that it
    // survived, was declared, was accepted or reached the panel. Unknown stays
    // null.
    bool sourceMetadata = false;    // the route carries the stream's metadata
    bool encodedMetadataRetained = false; // set only by something that inspects
                                          // the fed elementary stream (nobody yet)
    bool declarationSubmitted = false;    // a declaration travelled with Load
    std::optional<bool> declarationAccepted; // null = pending/unobserved
    bool decodingObserved = false;        // a frame arrived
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
    // Presentation that belongs to the current segment and was reached while
    // the attempt's own transport was observed (a genuine PLAYING callback). It
    // is the ONLY fact a resume checkpoint or a watched retirement may use: a
    // landing observed during preroll is a picture, not proof that playback
    // resumed. See CoreSnapshot::hasLanding for the observation itself.
    bool hasVerifiedPosition = false;
    int64_t verifiedPositionNs = 0;
    // Presentation samples outside this file's own duration, i.e. a media-time
    // basis that cannot be a position in the movie being played (see
    // presentationInFile). They are refused, never clamped, and counted so the
    // mismatch is evidence rather than a silent wrong position.
    uint64_t presentationOutOfFile = 0;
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
    // Cushion hold evidence: what is holding playback (independent of the
    // viewer's pause), when that hold began, how many hold episodes began and
    // how many were refills (underruns). Queued bytes are what each lane
    // currently holds; a lane that was not measured reports 0 bytes only when
    // the attempt has queues to report.
    HoldReason holdReason = HoldReason::None;
    int64_t holdSinceNs = 0;
    uint64_t holdCount = 0;
    uint64_t underruns = 0;
    uint64_t bufferedVideoBytes = 0;
    uint64_t bufferedAudioBytes = 0;
    // Typed terminal outcome reason, independent of the human-readable error.
    // None for every failure that did not come from a named core decision.
    TerminalReason terminalReason = TerminalReason::None;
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
    // Audio selection is a transaction, not a flag flip: it RELOADS the
    // pipeline (this firmware refuses the in-place codec change). The candidate
    // is qualified by planPlaybackRoute (an unsupported one is refused and the
    // audio that was playing keeps playing), the working route, verified
    // position and pause state are snapshotted, then the old pipeline is retired
    // and a fresh one is loaded for the requested stream, resuming at the
    // captured position. The subtitle lane is never part of the reload: an A/V
    // selection keeps the track it already extracts. The switch is committed
    // only from the preparation acknowledgement, target audio the pipeline
    // accepted inside SwitchReprimeWindow and a fresh verified presentation
    // inside the landing tolerance. A switch whose evidence never arrives
    // restores the previous track once, and a failed restore is a playback
    // error. True means admitted; what it became is audioSelection(). route() is
    // the route that is proven, not the one requested: it moves only when the
    // switch (or its rollback) settles, never when it is admitted.
    bool selectAudio(int streamIndex, std::string& error);
    const AudioSelectionResult& audioSelection() const { return audioSel_; }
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
    // The audio switch transaction. `target` is the track being proven: the
    // requested one, then the previous one while restoring.
    struct AudioSwitch {
        bool active = false;
        bool restoring = false;
        int target = -1;
        int previous = -1;
        AudioRoute previousAudio;
        // The route media is admitted and fed against while this transaction is
        // in flight: the target track, then the previous track while restoring.
        // The committed route_ moves only when the transaction settles.
        AudioRoute targetAudio;
        // The producer identity the reload's preparation was posted with. An
        // acknowledgement for any other identity belongs to another attempt (or
        // to the revision it superseded) and completes nothing.
        AttemptKey prepareKey;
        bool prepareAcked = false;
        // The position the reload resumes at, and the transport it restores: a
        // paused switch stays paused and stays pending until a resume feeds the
        // evidence it owes.
        int64_t resumeNs = 0;
        bool paused = false;
        int64_t startedActiveNs = 0; // active-playback origin of the budget
        SwitchReprimeWindow window; // target-audio acceptance, near the resume
        std::string refusal;        // why the target was given up on
    };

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
    // Transport genuinely observed for the segment this attempt presents: a
    // PLAYING callback, or one that arrived after a resume baselined the
    // transport. An accepted Play is readiness, never observation.
    bool transportObserved(const PipelineStats& st) const;
    // Whether a pipeline presentation sample can be a position in this file.
    // The pipeline reports media time in the units it was fed, which are elapsed
    // movie nanoseconds from the demuxer's attempt origin; a sample outside the
    // route's own duration is a mismatched basis and is never a position.
    bool presentationInFile(int64_t presentationNs) const;
    // Pop handed-off packets into the queues, bounded per tick; nothing is
    // converted or decoded here. Each lane is drained against its own room, so
    // a full lane never withholds the other one's evidence.
    bool drainFromIo();
    void feedQueues(int64_t nowNs);
    bool pushPacket(Packet&& pkt);
    void serviceLifecycle(int64_t nowNs);
    // Playback cushion hold policy: enters Refilling only when the established
    // video cushion falls below the low-water mark, pauses the firmware once,
    // resumes once after the cushion is back above the target, and clears only
    // after observed progress. A seek or switch invalidates the hold and its
    // fill goal; a verified short tail near EOF never enters Refilling.
    void serviceHold(int64_t nowNs);
    void enterHold(HoldReason reason, int64_t nowNs);
    void endHold();
    void resumeFromHold(int64_t nowNs);
    void holdTimedOut();
    bool observedProgressSince(const PipelineStats& st) const;
    bool mediaEndIngested() const { return eofSeen_ && lastSeq_ >= eofWatermark_; }
    size_t videoLowWaterBytes() const;
    // Drain, feed and the EOS decision for one tick; false when the attempt
    // may not pump (startup, setup acknowledgement or transport missing).
    void pumpMedia(int64_t nowNs);
    // Advance the audio switch: commit it from the evidence it requires, or
    // roll it back when the evidence never arrives.
    void serviceAudioSwitch();
    // The Load transaction for `audio` at `startNs`: video, HDR and Dolby
    // configuration are the route's, so a reload changes only the audio it was
    // asked for.
    LoadSpec loadSpecFor(const AudioRoute& audio, int64_t startNs) const;
    // Retire the pipeline this transaction replaces, proving the teardown.
    // False means nothing was torn down and the working route is untouched.
    bool retirePipeline(std::string& error);
    // One step of a switch, after retirePipeline(): establish a fresh producer
    // identity, prepare the explicitly requested stream at `resumeNs` and load a
    // new pipeline for it.
    bool loadAudioRoute(const AudioRoute& audio, int streamIndex, int64_t resumeNs,
                        std::string& error);
    // A failure while a switch is in flight is not a playback error until the
    // previous route could not be restored either.
    void audioSwitchFailure(const std::string& why);
    void failAudioRestore(const std::string& why);
    // The audio route this attempt admits and feeds: the committed route, or
    // the in-flight switch's target (the target track while it is being proven,
    // the previous track while restoring). A switch never feeds media through
    // the route it has not proven yet.
    const AudioRoute& feedAudioRoute() const;
    // Drop media the attempt key superseded. Every queued and pending packet
    // was ingested under one key; when it advances (audio switch, seek,
    // reprime) that media belongs to a route that is no longer active, so it is
    // dropped here and counted as stale instead of being submitted and failing
    // the route invariant.
    void fenceQueuedMedia();
    // Roll back to the track that was playing, once, with a fresh pipeline and
    // a new revision (the previous selection is never assumed to be live).
    void beginAudioRestore(const std::string& why);
    void enterDraining(int64_t nowNs);
    // Capture the post-setup evidence baselines: only a presentation from this
    // segment, within the target tolerance, can satisfy the landing.
    void armLanding(int64_t targetNs);
    int64_t nowNs() const;

    MediaIo& io_;
    AttemptKey key_;
    // The exported plane the attempt loads into; a reload loads into the same
    // one.
    std::string windowId_;
    std::shared_ptr<const OpenedMedia> inventory_;
    PipelineAdapter& pipe_;
    CoreConfig cfg_;
    // The COMMITTED route: what the attempt started with, or what an audio
    // switch proved. Admission and feeding use feedAudioRoute(), so an
    // admitted-but-unproven switch never moves this.
    RoutePlan route_;
    FeedScheduler sched_;
    PacketQueue videoQ_;
    PacketQueue audioQ_;
    std::optional<Packet> pending_; // queue-rejected packet, retained verbatim
    // The attempt key every queued and pending packet was ingested under; the
    // key fence in fenceQueuedMedia() compares it with key_.
    AttemptKey queuedKey_;
    CoreSnapshot snap_;
    bool eofSeen_ = false;      // EndOfInput observed from the producer
    uint64_t eofWatermark_ = 0; // last sequence the producer pushed: the fence
                                // natural EOS is proven against
    // Nothing is left to submit for the picture and everything fed was
    // presented: what follows is a legitimate audio tail, not a stalled
    // picture. EndOfInput is not required (see pumpMedia).
    bool audioTail_ = false;
    AudioSwitch audioSwitch_;
    AudioSelectionResult audioSel_;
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
    uint64_t loadErrorBase_ = 0; // cumulative pipeline callbacks before this Load
    uint64_t lastFrameReady_ = 0;
    uint64_t eosRequestId_ = 0;
    uint64_t eosGeneration_ = 0;
    // Cushion hold state. The viewer's pause is CoreState::Paused; these
    // fields describe only the internal hold. A hold that paused the firmware
    // stops feeding while the reader keeps filling the queues.
    HoldReason holdReason_ = HoldReason::None;
    int64_t holdSinceNs_ = 0;
    bool holdPausedFirmware_ = false;
    bool holdAwaitingProgress_ = false;
    bool cushionEstablished_ = false; // this segment reached the low-water mark
    uint64_t holdGoalBaseBytes_ = 0;
    uint64_t holdProgressFrameBase_ = 0;
    bool holdProgressHadPts_ = false;
    int64_t holdProgressPtsBase_ = 0;
    // The refill episode's resume watermark: the presentation the attempt last
    // observed before the involuntary hold began. Recovery must cross it on a
    // current-generation transport observation; trickle bytes, renewed tokens,
    // stale frames and ready callbacks never move the deadline or the mark.
    int64_t holdResumeWatermarkNs_ = 0;
    bool holdResumeWatermarkValid_ = false;
    // Genuine PLAYING callbacks baselined before the resume Play; a current
    // callback after it is the timely transport observation recovery needs.
    uint64_t holdProgressPlayingBase_ = 0;
};

} // namespace player
