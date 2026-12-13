#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

namespace player {

// What the route can do, decided before any pipeline call so a refusal is
// never discovered after quality was dropped.
enum class RouteDisposition {
    Playable,
    // The highest-priority track has no route but another original track
    // does: the viewer must choose. Never resolved automatically.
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
};

struct RoutePlan {
    RouteDisposition disposition = RouteDisposition::Playable;
    // Video (exactly one stream; multi-track files are refused rather than
    // interleaved into one queue).
    int videoStreamIndex = -1;
    std::string videoCodec; // pipeline name ("H264"/"HEVC"/"AV1"...)
    int width = 0, height = 0;
    int fpsRate = 0, fpsScale = 0;
    bool needAnnexB = false; // H.264/HEVC need AVCC -> Annex-B
    // Dolby Vision: profile > 0 means the route is DV (native or DV-only);
    // dual track means a separate EL track exists and must not be reordered.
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
// Route decision over an opened demuxer.
RoutePlan planPlaybackRoute(const Demuxer& demux, int chosenAudioStream = -1);

// Every clock field here is nanoseconds of one monotonic clock: the caller
// supplies the same unit to tick(), and the core never mixes units.
struct CoreConfig {
    // Injectable monotonic clock; steady_clock by default.
    std::function<int64_t()> clockNs;
    int64_t loadTimeoutNs = 15LL * 1000 * 1000 * 1000;
    int64_t firstFrameTimeoutNs = 20LL * 1000 * 1000 * 1000;
    int64_t stallTimeoutNs = 15LL * 1000 * 1000 * 1000;
    // Seek landing budget, measured in active playback only (a paused seek
    // keeps its requirement without consuming it).
    int64_t landingTimeoutNs = 10LL * 1000 * 1000 * 1000;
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

struct CoreSnapshot {
    CoreState state = CoreState::Idle;
    std::string error;
    // Presentation is only ever published from pipeline callbacks.
    bool hasPresentation = false;
    int64_t presentationNs = 0;
    int64_t requestedStartNs = 0;
    // Position a seek was observed to land on (keyframe-imprecise), never the
    // requested target.
    bool hasLanding = false;
    int64_t landingNs = 0;
    bool firstFrameSeen = false;
    bool eosRequested = false;
    uint64_t fedVideo = 0, fedAudio = 0, refused = 0;
    // Packets that reached the session but are not part of the active route
    // (other audio tracks, subtitles, unknown/data streams).
    uint64_t skipped = 0;
    // Scheduler's next eligible feed; 0 when something can be fed now.
    int64_t nextWakeDelayNs = 0;
};

// Exact EOS completion: the request this layer reserved, settled in the
// generation that reserved it, with nothing still pending.
bool eosCompletionProven(const PipelineStats& stats, uint64_t requestId,
                         uint64_t generation);

// One direct-play attempt over a demuxer and a pipeline adapter: route plan,
// single owner of initial Play, packet-conserving ingest (Annex-B conversion,
// per-stream filtering, retained rejected packets), scheduler-paced feeding,
// EOS lifecycle with settlement, and timeouts that fail loudly. Every state
// derives from observed adapter evidence; nothing is assumed.
class PlaybackCore {
public:
    struct StartSpec {
        int64_t startNs = 0;
        std::string windowId;
        // Explicit audio choice (planPlaybackRoute's chosenAudioStream).
        int audioStreamIndex = -1;
    };

    PlaybackCore(Demuxer& demux, PipelineAdapter& pipe, CoreConfig cfg = {});
    PlaybackCore(const PlaybackCore&) = delete;
    PlaybackCore& operator=(const PlaybackCore&) = delete;

    // Plan + demux seek to the start position + Load. Play stays owned by
    // the adapter's LOADCOMPLETED path; this never issues a duplicate Play.
    bool start(const StartSpec& spec, std::string& error);
    // Ingest/feed/lifecycle step. Called once per frame with the same clock
    // unit (nanoseconds) start/seek/resume use.
    void tick(int64_t nowNs);
    bool pause(std::string& error);
    bool resume(std::string& error);
    bool seek(int64_t targetNs, std::string& error);
    void stop(std::string& error);

    const CoreSnapshot& snapshot() const { return snap_; }
    const RoutePlan& route() const { return route_; }

private:
    void fail(const std::string& why);
    bool drainFromDemux(int64_t nowNs);
    void feedQueues(int64_t nowNs);
    bool pushPacket(Packet&& pkt);
    void serviceLifecycle(int64_t nowNs);
    void enterDraining(int64_t nowNs);
    // Capture the post-seek evidence baselines; required until a frame from
    // the new segment publishes a presentation.
    void armLanding();
    int64_t nowNs() const;

    Demuxer& demux_;
    PipelineAdapter& pipe_;
    CoreConfig cfg_;
    RoutePlan route_;
    AnnexBConverter converter_;
    FeedScheduler sched_;
    PacketQueue videoQ_;
    PacketQueue audioQ_;
    std::optional<Packet> pending_; // queue-rejected packet, retained verbatim
    CoreSnapshot snap_;
    bool eofSeen_ = false;
    bool demuxFailed_ = false;
    bool eosSent_ = false;
    bool awaitingLanding_ = false; // seek issued, no fresh presentation yet
    int64_t stageStartNs_ = 0;     // load/drain stage origin
    // Absolute: transport acceptance can never defer the first frame.
    int64_t firstFrameDeadlineNs_ = 0;
    int64_t lastProgressNs_ = 0; // last fresh frame/presentation evidence
    int64_t lastPresentationNs_ = 0;
    int64_t lastTickNs_ = 0;
    int64_t activeNs_ = 0; // active playback only (paused time excluded)
    int64_t landingArmedActiveNs_ = 0;
    uint64_t landingFrameBase_ = 0;
    uint64_t lastFrameReady_ = 0;
    uint64_t eosRequestId_ = 0;
    uint64_t eosGeneration_ = 0;
};

} // namespace player
